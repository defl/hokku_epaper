"""ServeScheduler: rotation fairness, stats, telemetry, persistence."""

from __future__ import annotations

import json
import random
from dataclasses import replace
from pathlib import Path

import pytest

from hokku.webserver.app_config import AppConfig
from hokku.webserver.image_manager_single import SingleThreadedImageManager
from hokku.webserver.orientation import Orientation
from hokku.webserver.screen_config import ScreenConfig
from hokku.webserver.serve_scheduler import ServeScheduler


def _setup(
    app_config: AppConfig, make_test_image, names: list[str]
) -> tuple[SingleThreadedImageManager, ServeScheduler]:
    upload = Path(app_config.upload_dir)
    for n in names:
        make_test_image(upload / n)
    mgr = SingleThreadedImageManager(app_config)
    mgr.sync()
    return mgr, ServeScheduler(mgr)


def _setup_with_sizes(
    app_config: AppConfig,
    make_test_image,
    name_sizes: list[tuple[str, tuple[int, int]]],
) -> tuple[SingleThreadedImageManager, ServeScheduler]:
    """Like _setup but lets the caller specify per-image dimensions."""
    upload = Path(app_config.upload_dir)
    for name, size in name_sizes:
        make_test_image(upload / name, size=size)
    mgr = SingleThreadedImageManager(app_config)
    mgr.sync()
    return mgr, ServeScheduler(mgr)


def test_pick_next_empty(app_config: AppConfig):
    mgr = SingleThreadedImageManager(app_config)
    sched = ServeScheduler(mgr)
    assert sched.pick_next(Orientation.NEUTRAL) is None


def test_pick_next_single(app_config: AppConfig, make_test_image):
    _, sched = _setup(app_config, make_test_image, ["a.png"])
    assert sched.pick_next(Orientation.NEUTRAL) == "a.png"


def test_fair_rotation(app_config: AppConfig, make_test_image):
    _, sched = _setup(app_config, make_test_image, ["a.png", "b.png", "c.png"])
    counts = {"a.png": 0, "b.png": 0, "c.png": 0}
    for _ in range(9):
        n = sched.pick_next(Orientation.NEUTRAL)
        assert n is not None
        sched.mark_served(n)
        counts[n] += 1
    assert counts == {"a.png": 3, "b.png": 3, "c.png": 3}


def test_tie_break_draws_from_full_tied_set(app_config: AppConfig, make_test_image, monkeypatch):
    """When multiple images share the minimum show_index, the pick must be
    drawn from that whole tied set via random.choice, not deterministically
    the alphabetically-first name — otherwise every rotation reset triggered
    by a new upload (_reconcile levelling the least-shown images) replays the
    same name-sorted prefix before later names ever get a turn."""
    calls = []
    original_choice = random.choice

    def spy_choice(seq):
        calls.append(sorted(seq))
        return original_choice(seq)

    # Patch before construction: ServeScheduler.__init__ already runs one
    # _precompute_all_locked pass itself, so patching after _setup() would
    # miss it and the cached pick from that pass would satisfy pick_next()
    # without ever re-invoking random.choice.
    monkeypatch.setattr("hokku.webserver.serve_scheduler.random.choice", spy_choice)
    _, sched = _setup(app_config, make_test_image, ["z.png", "a.png", "m.png"])
    sched.pick_next(Orientation.NEUTRAL)
    assert calls, "random.choice should be used to break show_index ties"
    assert calls[0] == ["a.png", "m.png", "z.png"]


def test_new_upload_preserves_cycle_progress(app_config: AppConfig, make_test_image):
    """A new upload must not let images already served this cycle cut back ahead
    of the laggard. Reconcile drops the newcomer in tied with the current
    least-shown image and normalises the rest down to that minimum, so the
    image still owed a turn keeps its priority. The old behaviour flattened
    every show_index to 1 on any new image, erasing how far the cycle had run
    and letting just-served names jump the queue again on the next upload."""
    mgr, sched = _setup(app_config, make_test_image, ["a.png", "b.png", "c.png"])
    # Round 1 serves everyone once; round 2 serves a and b again, so c lags.
    for n in ["a.png", "b.png", "c.png", "a.png", "b.png"]:
        sched.mark_served(n)

    # A genuinely new image arrives mid-cycle and triggers reconcile.
    make_test_image(Path(app_config.upload_dir) / "d.png")
    mgr.sync()
    sched.pick_next(Orientation.NEUTRAL)

    idx = {}
    for n in ("a.png", "b.png", "c.png", "d.png"):
        s = sched.stats_for(n)
        assert s is not None
        idx[n] = s.show_index
    # Laggard (c) and newcomer (d) share the minimum; already-served a and b
    # stay strictly ahead and cannot cut back in.
    assert idx["c.png"] == idx["d.png"] == min(idx.values())
    assert idx["a.png"] > idx["c.png"]
    assert idx["b.png"] > idx["c.png"]


def test_stats_after_serves(app_config: AppConfig, make_test_image):
    _, sched = _setup(app_config, make_test_image, ["a.png"])
    n = sched.pick_next(Orientation.NEUTRAL)
    assert n is not None
    sched.mark_served(n)
    s = sched.stats_for("a.png")
    assert s is not None
    assert s.total_show_count == 1
    assert s.last_served_at is not None


def test_persistence(app_config: AppConfig, make_test_image):
    mgr, sched = _setup(app_config, make_test_image, ["a.png", "b.png"])
    sched.mark_served("a.png")
    sched.mark_served("b.png")

    # New scheduler instance over the same files
    sched2 = ServeScheduler(mgr)
    stats_a = sched2.stats_for("a.png")
    assert stats_a is not None
    assert stats_a.total_show_count == 1
    last = sched2.last_served()
    assert last is not None and last[0] == "b.png"


def test_telemetry_record(app_config: AppConfig):
    mgr = SingleThreadedImageManager(app_config)
    sched = ServeScheduler(mgr)
    sched.record_screen_call("frame-01", "192.168.1.5", 300, None, 3800, None)
    screens = sched.screens()
    assert "frame-01" in screens
    s = screens["frame-01"]
    assert s.ip == "192.168.1.5"
    assert s.request_count == 1
    assert s.battery_mv == 3800
    assert s.battery_percent is not None and 0 <= s.battery_percent <= 100


def test_f13_legacy_battery_estimate_does_not_survive_reload(app_config: AppConfig):
    path = Path(app_config.cache_dir) / "serve_scheduler.json"
    entry = {"screen_model": "bigme_f13", "battery_mv": 4130, "battery_percent": 100}
    path.write_text(json.dumps({"screens": {"bigme-f13": entry}}))
    scheduler = ServeScheduler(SingleThreadedImageManager(app_config))
    screen = scheduler.screens()["bigme-f13"]
    assert screen.battery_mv == 4130 and screen.battery_percent is None


def test_f13_trial_rollback_survives_rename_restart_and_library_change(app_config):
    manager = SingleThreadedImageManager(app_config)
    scheduler = ServeScheduler(manager)
    mac = "02:12:34:ab:cd:ef"

    def poll(version, state, selected="1.4.0"):
        sid = scheduler.record_screen_call(
            "original",
            "1.1.1.1",
            300,
            "photo.png",
            None,
            state,
            firmware_version=version,
            screen_model="bigme_f13",
            mac=mac,
            ota_version=selected,
        )
        return scheduler.ota_signal_for(sid, "bigme_f13", mac, selected, 5)

    assert not poll("1.3.0", {"ota": 1})
    scheduler.set_ota_pending("original", True, f13_target="1.4.0")
    assert poll("1.3.0", {"ota": 1})
    scheduler.rename_screen("original", "Hall")
    scheduler = ServeScheduler(manager)
    assert not poll("1.4.0", {"ota": 0, "ota_trial": 1}, selected="1.5.0")
    assert scheduler.is_awaiting_ota_confirmation("Hall")
    scheduler = ServeScheduler(manager)
    assert not poll("1.3.0", {"ota": 1}, selected="1.5.0")
    assert not scheduler.is_ota_pending("Hall")
    assert not scheduler.is_awaiting_ota_confirmation("Hall")
    scheduler = ServeScheduler(manager)
    assert not poll("1.3.0", {"ota": 1})
    error = scheduler.screens()["Hall"].ota_error
    assert error and "rollback" in error and "1.4.0" in error and "1.3.0" in error


@pytest.mark.parametrize("factory", [False, True])
def test_f13_upgrade_never_signals_twice_after_restart(app_config, factory):
    manager = SingleThreadedImageManager(app_config)
    scheduler = ServeScheduler(manager)
    mac = "02:12:34:ab:cd:ef"
    state = {"ota": 1, "ota_oem": 1} if factory else {"ota": 1}

    def poll():
        sid = scheduler.record_screen_call(
            "Den",
            "1.1.1.1",
            300,
            "photo.png",
            None,
            state,
            firmware_version="1.2.8",
            screen_model="bigme_f13",
            mac=mac,
            ota_version="1.2.9",
        )
        return scheduler.ota_signal_for(sid, "bigme_f13", mac, "1.2.9", 5, replace_factory=factory)

    assert not poll()
    scheduler.set_ota_pending(
        "Den", True, f13_target="1.2.9", replace_factory_mac=mac if factory else None
    )
    assert poll()
    scheduler = ServeScheduler(manager)
    assert not poll()
    assert not scheduler.is_ota_pending("Den")
    error = scheduler.screens()["Den"].ota_error
    assert error and "inspect" in error


def test_f13_failed_or_stale_consent_cannot_authorise_a_write(app_config, monkeypatch):
    manager = SingleThreadedImageManager(app_config)
    scheduler = ServeScheduler(manager)
    mac = "02:12:34:ab:cd:ef"
    target = "1.2.9"

    def poll():
        sid = scheduler.record_screen_call(
            "Den",
            "1.1.1.1",
            300,
            "photo.png",
            None,
            {"ota": 1, "ota_oem": 1},
            firmware_version="1.2.8",
            screen_model="bigme_f13",
            mac=mac,
            ota_version=target,
        )
        return scheduler.ota_signal_for(sid, "bigme_f13", mac, target, 5, replace_factory=True)

    def fail_save(payload):
        raise OSError("disk full")

    assert not poll()
    with monkeypatch.context() as patch:
        patch.setattr(scheduler, "_atomic_write_json", fail_save)
        with pytest.raises(OSError, match="disk full"):
            scheduler.set_ota_pending("Den", True, f13_target=target, replace_factory_mac=mac)
    assert not poll()

    scheduler.set_ota_pending("Den", True, f13_target=target, replace_factory_mac=mac)
    # A persisted target edited independently of the consent cannot reuse it.
    db = Path(app_config.cache_dir) / "serve_scheduler.json"
    data = json.loads(db.read_text())
    target = "1.3.0"
    data["f13_ota_targets"][scheduler.resolve(name="Den")] = target
    db.write_text(json.dumps(data))
    scheduler = ServeScheduler(manager)
    assert not poll()
    assert not scheduler.is_ota_pending("Den")


def test_f13_reflash_cannot_follow_a_changed_library_pin(app_config):
    scheduler = ServeScheduler(SingleThreadedImageManager(app_config))
    mac = "02:12:34:ab:cd:ef"
    scheduler.record_screen_call(
        "Den",
        "1.1.1.1",
        300,
        None,
        None,
        {"ota": 1},
        screen_model="bigme_f13",
        mac=mac,
        firmware_version="1.3.0",
    )
    scheduler.set_ota_pending("Den", True, reflash=True, f13_target="1.3.0")
    sid = scheduler.record_screen_call(
        "Den",
        "1.1.1.1",
        300,
        "photo.png",
        None,
        {"ota": 1},
        ota_version="1.4.0",
        screen_model="bigme_f13",
        mac=mac,
        firmware_version="1.3.0",
    )
    assert not scheduler.ota_signal_for(sid, "bigme_f13", mac, "1.4.0", 5)
    assert not scheduler.is_ota_pending("Den")
    error = scheduler.screens()["Den"].ota_error
    assert error and "selection changed" in error


def test_f13_trial_cannot_arm_an_update_or_revive_a_cancelled_request(app_config):
    scheduler = ServeScheduler(SingleThreadedImageManager(app_config))
    mac = "02:12:34:ab:cd:ef"

    def poll(version, state):
        return scheduler.record_screen_call(
            "Den",
            "1.1.1.1",
            300,
            None,
            None,
            state,
            firmware_version=version,
            screen_model="bigme_f13",
            mac=mac,
            ota_version="1.4.0",
        )

    trial = {"ota": 0, "ota_trial": 1}
    poll("1.4.0", trial)
    assert not scheduler.is_ota_pending("Den")
    poll("1.3.0", {"ota": 1})
    scheduler.set_ota_pending("Den", True, f13_target="1.4.0")
    # A KEEP response has not actually signalled the queued update.
    poll("1.4.0", trial)
    assert not scheduler.is_ota_pending("Den")
    sid = poll("1.3.0", {"ota": 1})
    scheduler.set_ota_pending("Den", True, f13_target="1.4.0")
    assert scheduler.ota_signal_for(sid, "bigme_f13", mac, "1.4.0", 5)
    scheduler.clear_ota_pending("Den")
    poll("1.4.0", trial)
    assert not scheduler.is_ota_pending("Den")
    assert not scheduler.is_awaiting_ota_confirmation("Den")
    poll("1.3.0", {"ota": 1})
    assert not scheduler.ota_signal_for(sid, "bigme_f13", mac, "1.4.0", 5)
    assert scheduler.screens()["Den"].ota_error is None


def test_cal_mean_accumulates_and_seeds(app_config: AppConfig):
    """Reported cal_ppm folds into a MAC-pinned mean; cal_seed_for returns it."""
    mgr = SingleThreadedImageManager(app_config)
    sched = ServeScheduler(mgr)
    mac = "aa:bb:cc:dd:ee:ff"
    # First report seeds the mean directly; later reports EMA toward them.
    sched.record_screen_call("frame-1", "1.1.1.1", 300, None, None, None, mac=mac, cal_ppm=10000)
    mean, n = sched.cal_seed_for("frame-1")
    assert mean == 10000 and n == 1
    for _ in range(20):
        sched.record_screen_call(
            "frame-1", "1.1.1.1", 300, None, None, None, mac=mac, cal_ppm=12000
        )
    mean, n = sched.cal_seed_for("frame-1")
    assert 10000 < mean <= 12000 and n == 21
    # Resolvable by MAC as well as by name.
    assert sched.cal_seed_for(mac=mac) == sched.cal_seed_for("frame-1")


def test_cal_seed_unknown_is_zero(app_config: AppConfig):
    mgr = SingleThreadedImageManager(app_config)
    sched = ServeScheduler(mgr)
    assert sched.cal_seed_for("nobody") == (0, 0)
    # A device that never reported cal_ppm has no mean to seed with.
    sched.record_screen_call("frame-1", "1.1.1.1", 300, None, None, None, mac="a1:a1:a1:a1:a1:a1")
    assert sched.cal_seed_for("frame-1") == (0, 0)


def test_known_screen_keeps_the_servers_name(app_config: AppConfig):
    """Once the server knows a device (by MAC) it owns the name: a different
    reported name doesn't rename the record, and calibration stays with it."""
    mgr = SingleThreadedImageManager(app_config)
    sched = ServeScheduler(mgr)
    mac = "de:ad:be:ef:00:01"
    sched.record_screen_call("old-name", "1.1.1.1", 300, None, None, None, mac=mac, cal_ppm=8000)
    sched.record_screen_call("new-name", "1.1.1.1", 300, None, None, None, mac=mac, cal_ppm=8000)
    assert list(sched.screens()) == ["old-name"]
    assert sched.identify("new-name", mac) == "old-name"
    mean, n = sched.cal_seed_for("old-name")
    assert mean == 8000 and n == 2


def test_rename_keeps_the_record(app_config: AppConfig):
    """A UI rename changes the server's name at once; the device, still
    reporting its old name, is handled under the new one."""
    mgr = SingleThreadedImageManager(app_config)
    sched = ServeScheduler(mgr)
    mac = "de:ad:be:ef:00:02"
    sched.record_screen_call("old", "1.1.1.1", 300, None, None, None, mac=mac, cal_ppm=7000)
    sid = sched.resolve(name="old")

    sched.rename_screen("old", "hallway")
    assert list(sched.screens()) == ["hallway"]
    assert sched.identify("old", mac) == "hallway"
    sched.record_screen_call("old", "1.1.1.1", 300, None, None, None, mac=mac)
    assert list(sched.screens()) == ["hallway"]
    assert sched.resolve(name="hallway") == sid
    assert sched.cal_seed_for("hallway") == (7000, 1)
    assert list(ServeScheduler(mgr).screens()) == ["hallway"]  # persisted


def test_rename_conflicts(app_config: AppConfig):
    sched = ServeScheduler(SingleThreadedImageManager(app_config))
    sched.record_screen_call("a", "1.1.1.1", 300, None, None, None, mac="aa:aa:aa:aa:aa:01")
    sched.record_screen_call("b", "1.1.1.2", 300, None, None, None, mac="aa:aa:aa:aa:aa:02")
    with pytest.raises(ValueError, match="already used"):
        sched.rename_screen("a", "b")
    with pytest.raises(KeyError):
        sched.rename_screen("nobody", "d")
    sched.rename_screen("a", "a")  # no-op
    assert set(sched.screens()) == {"a", "b"}


def test_new_screen_with_a_taken_name_gets_a_unique_one(app_config: AppConfig):
    """Two devices reporting the same name (e.g. two F7s on the default) become
    two records; the second is given a unique name, which is sent back."""
    sched = ServeScheduler(SingleThreadedImageManager(app_config))
    assert sched.identify("bigme-f7", "aa:aa:aa:aa:aa:01") == "bigme-f7"
    assert sched.identify("bigme-f7", "aa:aa:aa:aa:aa:02") == "bigme-f7-2"
    assert sched.identify("bigme-f7", "aa:aa:aa:aa:aa:03") == "bigme-f7-3"
    assert sched.identify("bigme-f7", "aa:aa:aa:aa:aa:02") == "bigme-f7-2"  # stable
    assert set(sched.screens()) == {"bigme-f7", "bigme-f7-2", "bigme-f7-3"}


def test_calibration_reattaches_when_mac_appears(app_config: AppConfig):
    """A device first seen by name only (pre-update FW) keeps its record when a
    later check-in brings a MAC."""
    mgr = SingleThreadedImageManager(app_config)
    sched = ServeScheduler(mgr)
    sched.record_screen_call("frame-1", "1.1.1.1", 300, None, None, None)  # no MAC yet
    sched.record_screen_call("frame-1", "1.1.1.1", 300, None, None, None, mac="ab:cd:ef:01:02:03")
    assert len(sched.screens()) == 1
    assert sched.resolve(mac="ab:cd:ef:01:02:03") == sched.resolve(name="frame-1")


def test_same_name_different_mac_does_not_hijack(app_config: AppConfig):
    """Two devices sharing a name but with different MACs stay distinct records
    (calibration is never cross-contaminated)."""
    mgr = SingleThreadedImageManager(app_config)
    sched = ServeScheduler(mgr)
    sched.record_screen_call(
        "dup", "1.1.1.1", 300, None, None, None, mac="11:11:11:11:11:11", cal_ppm=5000
    )
    sched.record_screen_call(
        "dup", "1.1.1.2", 300, None, None, None, mac="22:22:22:22:22:22", cal_ppm=9000
    )
    assert sched.cal_seed_for(mac="11:11:11:11:11:11") == (5000, 1)
    assert sched.cal_seed_for(mac="22:22:22:22:22:22") == (9000, 1)


def test_legacy_name_keyed_db_migrates(app_config: AppConfig, make_test_image):
    """An old name-keyed serve_scheduler.json loads into the sid-keyed model."""
    mgr, sched = _setup(app_config, make_test_image, ["a.png"])
    sched.record_screen_call("frame-1", "1.1.1.1", 300, None, 3800, None)
    sched.set_screen_config("frame-1", ScreenConfig(orientation=Orientation.PORTRAIT))
    # Rewrite the DB in the legacy (schema 1, name-keyed) shape.
    db = Path(app_config.cache_dir) / "serve_scheduler.json"
    data = json.loads(db.read_text())
    data.pop("schema", None)
    data.pop("sid_seq", None)
    data["screens"] = {"frame-1": next(iter(data["screens"].values()))}
    data["screen_configs"] = {"frame-1": next(iter(data["screen_configs"].values()))}
    db.write_text(json.dumps(data))

    sched2 = ServeScheduler(mgr)
    screens = sched2.screens()
    assert "frame-1" in screens
    assert sched2.get_screen_config("frame-1").orientation == Orientation.PORTRAIT


def test_orphan_dropped_on_pick(app_config: AppConfig, make_test_image):
    mgr, sched = _setup(app_config, make_test_image, ["a.png", "b.png"])
    sched.mark_served("a.png")
    # Remove a.png from disk + manager
    mgr.remove("a.png")
    sched.pick_next(Orientation.NEUTRAL)
    assert "a.png" not in sched.stats()


# ── Orientation filter tests ──────────────────────────────────────────────────


def test_pick_next_orientation_filter_landscape(app_config: AppConfig, make_test_image):
    # 40×30 = landscape, 30×40 = portrait
    _, sched = _setup_with_sizes(
        app_config,
        make_test_image,
        [
            ("land.png", (40, 30)),
            ("port.png", (30, 40)),
        ],
    )
    result = sched.pick_next(Orientation.LANDSCAPE)
    assert result == "land.png"


def test_pick_next_orientation_filter_portrait(app_config: AppConfig, make_test_image):
    _, sched = _setup_with_sizes(
        app_config,
        make_test_image,
        [
            ("land.png", (40, 30)),
            ("port.png", (30, 40)),
        ],
    )
    result = sched.pick_next(Orientation.PORTRAIT)
    assert result == "port.png"


def test_pick_next_neutral_includes_all(app_config: AppConfig, make_test_image):
    _, sched = _setup_with_sizes(
        app_config,
        make_test_image,
        [
            ("land.png", (40, 30)),
            ("port.png", (30, 40)),
        ],
    )
    # NEUTRAL = no filter, so the first pick is whichever has lowest show_index (alphabetical tie-break)
    result = sched.pick_next(Orientation.NEUTRAL)
    assert result in ("land.png", "port.png")


def test_pick_next_neutral_image_eligible_under_any_filter(app_config: AppConfig, make_test_image):
    # 30×30 = square = NEUTRAL
    _, sched = _setup_with_sizes(
        app_config,
        make_test_image,
        [
            ("square.png", (30, 30)),
        ],
    )
    assert sched.pick_next(Orientation.LANDSCAPE) == "square.png"
    assert sched.pick_next(Orientation.PORTRAIT) == "square.png"
    assert sched.pick_next(Orientation.NEUTRAL) == "square.png"


def test_pick_next_orientation_filter_no_match_returns_none(app_config: AppConfig, make_test_image):
    # Only portrait images; requesting landscape yields None
    _, sched = _setup_with_sizes(
        app_config,
        make_test_image,
        [
            ("port.png", (30, 40)),
        ],
    )
    assert sched.pick_next(Orientation.LANDSCAPE) is None


def test_peek_next_no_side_effects(app_config: AppConfig, make_test_image):
    _, sched = _setup(app_config, make_test_image, ["a.png"])
    before = sched._next_for.copy()
    _ = sched.peek_next(Orientation.NEUTRAL)
    assert sched._next_for == before
    s = sched.stats_for("a.png")
    assert s is None or s.total_show_count == 0


def test_set_screen_config_preserves_all_fields(app_config: AppConfig):
    mgr = SingleThreadedImageManager(app_config)
    sched = ServeScheduler(mgr)

    cfg1 = ScreenConfig(orientation=Orientation.LANDSCAPE, filter_by_orientation=True)
    sched.set_screen_config("s1", cfg1)

    # Update only orientation — filter_by_orientation must survive
    current = sched.get_screen_config("s1")
    sched.set_screen_config("s1", replace(current, orientation=Orientation.PORTRAIT))
    updated = sched.get_screen_config("s1")
    assert updated.orientation == Orientation.PORTRAIT
    assert updated.filter_by_orientation is True


def test_unknown_screen_defaults_to_landscape(app_config: AppConfig):
    """A never-seen screen returns ScreenConfig() with the dataclass default."""
    mgr = SingleThreadedImageManager(app_config)
    sched = ServeScheduler(mgr)
    cfg = sched.get_screen_config("never-seen")
    assert cfg.orientation == Orientation.LANDSCAPE
    assert cfg.filter_by_orientation is False


def test_precompute_recomputes_all_orientations_on_mark_served(
    app_config: AppConfig, make_test_image
):
    _, sched = _setup_with_sizes(
        app_config,
        make_test_image,
        [
            ("land.png", (40, 30)),
            ("port.png", (30, 40)),
        ],
    )
    # After mark_served, _next_for should update for all orientations
    sched.mark_served("land.png")
    assert (
        sched._next_for[Orientation.LANDSCAPE] is not None
        or sched._next_for[Orientation.NEUTRAL] == "port.png"
    )
    assert sched._next_for[Orientation.PORTRAIT] == "port.png"


def test_precompute_all_locked_landscape_only(app_config: AppConfig, make_test_image):
    # Only landscape images: NEUTRAL and LANDSCAPE point to same image, PORTRAIT is None
    _, sched = _setup_with_sizes(
        app_config,
        make_test_image,
        [
            ("land.png", (40, 30)),
        ],
    )
    assert sched._next_for[Orientation.NEUTRAL] == "land.png"
    assert sched._next_for[Orientation.LANDSCAPE] == "land.png"
    assert sched._next_for[Orientation.PORTRAIT] is None


def test_precompute_all_locked_mixed(app_config: AppConfig, make_test_image):
    _, sched = _setup_with_sizes(
        app_config,
        make_test_image,
        [
            ("land.png", (40, 30)),
            ("port.png", (30, 40)),
        ],
    )
    # Both orientations have a candidate; NEUTRAL picks alphabetically first (both show_index=0)
    assert sched._next_for[Orientation.LANDSCAPE] == "land.png"
    assert sched._next_for[Orientation.PORTRAIT] == "port.png"
    assert sched._next_for[Orientation.NEUTRAL] in ("land.png", "port.png")


def test_precompute_all_locked_neutral_images_appear_in_all_slots(
    app_config: AppConfig, make_test_image
):
    # Square image (NEUTRAL) should be picked for all three orientation slots
    _, sched = _setup_with_sizes(
        app_config,
        make_test_image,
        [
            ("square.png", (30, 30)),
        ],
    )
    assert sched._next_for[Orientation.NEUTRAL] == "square.png"
    assert sched._next_for[Orientation.LANDSCAPE] == "square.png"
    assert sched._next_for[Orientation.PORTRAIT] == "square.png"


# ── Label filter ──────────────────────────────────────────────────────────────


def _label(mgr: SingleThreadedImageManager, name: str, *labels: str) -> None:
    assert mgr.set_labels([name], replace_with=tuple(labels)) == []


def test_pick_next_without_labels_is_unchanged(app_config: AppConfig, make_test_image):
    """The default filter is the pre-labels code path: same precomputed pick."""
    mgr, sched = _setup(app_config, make_test_image, ["a.png", "b.png"])
    _label(mgr, "a.png", "kitchen")
    expected = sched.peek_next(Orientation.NEUTRAL)
    assert sched.pick_next(Orientation.NEUTRAL, frozenset()) == expected


def test_pick_next_honours_label_filter(app_config: AppConfig, make_test_image):
    mgr, sched = _setup(app_config, make_test_image, ["a.png", "b.png", "c.png"])
    _label(mgr, "a.png", "kitchen")
    _label(mgr, "b.png", "summer", "kitchen")
    for _ in range(12):
        n = sched.pick_next(Orientation.NEUTRAL, frozenset({"kitchen"}))
        assert n is not None and n in ("a.png", "b.png")
        sched.mark_served(n)


def test_label_filter_is_any_of(app_config: AppConfig, make_test_image):
    mgr, sched = _setup(app_config, make_test_image, ["a.png", "b.png", "c.png"])
    _label(mgr, "a.png", "kitchen")
    _label(mgr, "b.png", "summer")
    seen = set()
    for _ in range(20):
        n = sched.pick_next(Orientation.NEUTRAL, frozenset({"kitchen", "summer"}))
        assert n is not None and n != "c.png"
        seen.add(n)
        sched.mark_served(n)
    assert seen == {"a.png", "b.png"}


def test_label_filter_with_no_match_serves_nothing(app_config: AppConfig, make_test_image):
    _, sched = _setup(app_config, make_test_image, ["a.png"])
    assert sched.pick_next(Orientation.NEUTRAL, frozenset({"winter"})) is None


def test_label_filter_stays_fair_within_the_subset(app_config: AppConfig, make_test_image):
    """Filtered screens rotate through their own pool, least-shown first."""
    mgr, sched = _setup(app_config, make_test_image, ["a.png", "b.png", "c.png", "d.png"])
    for n in ("a.png", "b.png", "c.png"):
        _label(mgr, n, "hall")
    counts = {"a.png": 0, "b.png": 0, "c.png": 0}
    for _ in range(9):
        n = sched.pick_next(Orientation.NEUTRAL, frozenset({"hall"}))
        assert n is not None
        sched.mark_served(n)
        counts[n] += 1
    assert counts == {"a.png": 3, "b.png": 3, "c.png": 3}


def test_label_filter_combines_with_orientation(app_config: AppConfig, make_test_image):
    mgr, sched = _setup_with_sizes(
        app_config,
        make_test_image,
        [("land.png", (800, 600)), ("port.png", (600, 800)), ("port2.png", (600, 800))],
    )
    _label(mgr, "land.png", "hall")
    _label(mgr, "port.png", "hall")
    for _ in range(6):
        n = sched.pick_next(Orientation.PORTRAIT, frozenset({"hall"}))
        assert n == "port.png"
        sched.mark_served("port.png")


def test_has_eligible_checks_labels_and_orientation(app_config: AppConfig, make_test_image):
    mgr, sched = _setup_with_sizes(
        app_config, make_test_image, [("land.png", (800, 600)), ("port.png", (600, 800))]
    )
    _label(mgr, "land.png", "hall")
    assert sched.has_eligible(Orientation.NEUTRAL, frozenset())
    assert sched.has_eligible(Orientation.NEUTRAL, frozenset({"hall"}))
    assert sched.has_eligible(Orientation.LANDSCAPE, frozenset({"hall"}))
    assert not sched.has_eligible(Orientation.PORTRAIT, frozenset({"hall"}))
    assert not sched.has_eligible(Orientation.NEUTRAL, frozenset({"winter"}))


def test_screen_labels_persist(app_config: AppConfig, make_test_image):
    mgr, sched = _setup(app_config, make_test_image, ["a.png"])
    sched.set_screen_config("frame-1", ScreenConfig(labels=("hall", "summer")))
    sched2 = ServeScheduler(mgr)
    assert sched2.get_screen_config("frame-1").labels == ("hall", "summer")
