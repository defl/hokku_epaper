"""ServeScheduler: rotation + serve stats + screen telemetry on top of ImageManager.

One DB file (``serve_scheduler.json``) carries all of:
- ``by_name``: per-image rotation pointer + cumulative stats
- ``last_served``: which image was served last (used for time-shown attribution)
- ``screens``: per-screen telemetry (request count, battery, frame state)
- ``next_for``: pre-computed next image per orientation (LANDSCAPE, PORTRAIT, NEUTRAL)
"""

from __future__ import annotations

import json
import logging
import random
import threading
import time
from dataclasses import asdict, dataclass, replace
from pathlib import Path

from hokku.webserver.filesystem import atomic_write_json
from hokku.webserver.image_manager_abstract import AbstractImageManager
from hokku.webserver.image_record import ConvertStatus, ImageRecord
from hokku.webserver.labels import matches_labels
from hokku.webserver.orientation import Orientation
from hokku.webserver.screen_config import ScreenConfig
from hokku.webserver.screen_headers import (
    advertises_ota,
    battery_percent,
    parse_battery_header,
    reports_f13_oem,
    reports_f13_trial,
)

logger = logging.getLogger(__name__)


_DB_FILENAME = "serve_scheduler.json"

# Long-term calibration mean: EMA weight for each new per-device report. Kept
# small so the pinned mean is stable — it exists to SEED cold-start devices; the
# device's own on-board EMA is the responsive control loop.
_CAL_MEAN_ALPHA = 0.1


@dataclass(frozen=True)
class ServeStats:
    show_index: int
    last_served_at: float | None
    total_show_count: int
    total_show_minutes: float

    def to_dict(self) -> dict:
        return asdict(self)

    @classmethod
    def from_dict(cls, d: dict) -> ServeStats:
        return cls(
            show_index=int(d.get("show_index", 0)),
            last_served_at=d.get("last_served_at"),
            total_show_count=int(d.get("total_show_count", 0)),
            total_show_minutes=float(d.get("total_show_minutes", 0.0)),
        )


@dataclass(frozen=True)
class ScreenTelemetryEntry:
    # Human-readable, user-set screen name (required + unique). It is the
    # dashboard/API handle, but NOT the storage key — records are keyed by a
    # server-assigned sid so identity survives a rename, and the MAC (below)
    # pins it across a reflash.
    name: str
    ip: str
    request_count: int
    last_seen_at: float
    last_sleep_seconds: int | None
    last_served: str | None
    battery_mv: int | None
    battery_seen_at: float | None
    frame_state: dict | None
    last_log: str
    last_log_at: float
    firmware_version: str | None
    firmware_build: str | None
    # WiFi MAC (lowercase aa:bb:cc:dd:ee:ff), the durable per-device key. None
    # until the device runs firmware new enough to send X-Screen-Mac.
    mac: str | None = None
    # The pin survives a downgrade, but name-only firmware cannot adopt a rename.
    mac_reported: bool = False
    # Deep-sleep oscillator-drift calibration, pinned to this record.
    #   cal_ppm      — the device's most recently reported correction.
    #   cal_mean_ppm — the server's long-term mean, handed back as a cold-start
    #                  seed (a reflashed device re-adopts it, keyed by MAC).
    #   cal_samples  — measurements behind the mean (the seed's trust weight).
    cal_ppm: int | None = None
    cal_mean_ppm: float | None = None
    cal_samples: int = 0
    # Last OTA error (migration failure, exhausted retries or rollback).
    ota_error: str | None = None
    ota_error_at: float | None = None
    # Hardware model this screen self-reported via X-Screen-Model (e.g.
    # "huessen_epf1301", "bigme_f7"). None until the screen first identifies.
    screen_model: str | None = None

    @property
    def battery_percent(self) -> int | None:
        # Never trust estimates cached by older servers with a different curve.
        return battery_percent(self.battery_mv, self.screen_model)

    @property
    def ota_capable(self) -> bool:
        if self.screen_model == "bigme_f13" and not self.renamable:
            return False
        return advertises_ota(self.frame_state, self.screen_model)

    @property
    def ota_oem(self) -> bool:
        return self.renamable and reports_f13_oem(self.frame_state, self.screen_model)

    @property
    def renamable(self) -> bool:
        return self.mac is not None and self.mac_reported

    def to_dict(self) -> dict:
        return asdict(self)

    @classmethod
    def from_dict(cls, d: dict) -> ScreenTelemetryEntry:
        return cls(
            name=d.get("name", ""),
            ip=d.get("ip", ""),
            request_count=int(d.get("request_count", 0)),
            last_seen_at=float(d.get("last_seen_at", 0.0)),
            last_sleep_seconds=d.get("last_sleep_seconds"),
            last_served=d.get("last_served"),
            battery_mv=d.get("battery_mv"),
            battery_seen_at=d.get("battery_seen_at"),
            frame_state=d.get("frame_state"),
            last_log=d.get("last_log", ""),
            last_log_at=float(d.get("last_log_at", 0.0)),
            firmware_version=d.get("firmware_version"),
            firmware_build=d.get("firmware_build"),
            mac=d.get("mac"),
            mac_reported=d.get("mac_reported", bool(d.get("mac"))),
            cal_ppm=d.get("cal_ppm"),
            cal_mean_ppm=d.get("cal_mean_ppm"),
            cal_samples=int(d.get("cal_samples", 0)),
            ota_error=d.get("ota_error"),
            ota_error_at=d.get("ota_error_at"),
            screen_model=d.get("screen_model"),
        )


class ServeScheduler:
    """Fair-rotation scheduler + screen telemetry collector."""

    def __init__(self, manager: AbstractImageManager) -> None:
        self._manager = manager
        self._db_path = Path(manager.config.cache_dir) / _DB_FILENAME
        self._lock = threading.RLock()
        self._stats: dict[str, ServeStats] = {}  # keyed by IMAGE name (rotation)
        # Screen records are keyed by a server-assigned stable sid; name and MAC
        # are unique secondary indexes so a record is findable by either and its
        # identity (and calibration) survives a rename or a reflash.
        self._screens: dict[str, ScreenTelemetryEntry] = {}
        self._screen_configs: dict[str, ScreenConfig] = {}
        self._by_name: dict[str, str] = {}  # name -> sid
        self._by_mac: dict[str, str] = {}  # mac  -> sid
        self._sid_seq: int = 0
        # Screens whose user has toggled "update firmware on next refresh" ON.
        # For a version UPGRADE we keep signalling until the device reports the
        # target version (bounded auto-retry, so a dropped download self-heals);
        # for a same-version RE-FLASH we can't confirm by version, so it stays a
        # one-shot. F13 always sends once: a failed transfer may have already
        # erased its peer. Keep the receipt open through the trial boot.
        # _ota_attempts counts signals for the retry cap. All persisted so a
        # pending request survives a server restart.
        self._ota_pending: set[str] = set()
        self._ota_reflash: set[str] = set()
        self._ota_attempts: dict[str, int] = {}
        # Only a request made for an identified, A/B-capable F13 gets a
        # target. Never manufacture one from a trial poll or a name-only flag.
        self._f13_targets: dict[str, str] = {}
        # Consent is only valid for the pending target on this physical frame.
        # Never reconstruct it from the device's capability or a legacy queue.
        self._f13_factory: dict[str, dict[str, str]] = {}
        self._f13_trials: set[str] = set()
        self._last_served: tuple[str, float] | None = None
        self._next_for: dict[Orientation, str | None] = dict.fromkeys(Orientation, None)
        self._load()
        # Pre-determine the next image right now so the UI can show it
        # immediately without waiting for the first screen request.
        with self._lock:
            ready = [r for r in self._manager.list() if r.convert_status == ConvertStatus.OK]
            if ready:
                ready_names = {r.name for r in ready}
                self._reconcile(ready_names)
                self._precompute_all_locked(ready)

    # ── Rotation ─────────────────────────────────────────────────

    def pick_next(
        self, orientation: Orientation, labels: frozenset[str] = frozenset()
    ) -> str | None:
        """Return the pre-determined next image for the given orientation filter.

        orientation=NEUTRAL means no filter — returns the global best next image.
        Reconciles state with manager.list() before returning — adds new
        entries, drops orphans, resets show_index for everyone when a new
        image appears so it gets a fair chance immediately.

        ``labels`` narrows the pool further to images carrying any of them.
        Label filters are per screen, so they are not part of the shared
        pre-computed slots: the slot is honoured when it passes the filter
        (which is how a pinned "Show next" still lands on a labelled screen),
        otherwise the least-shown eligible image is chosen on the spot.
        """
        with self._lock:
            ready = [r for r in self._manager.list() if r.convert_status == ConvertStatus.OK]
            ready_names = {r.name for r in ready}
            self._reconcile(ready_names)

            if not ready:
                self._next_for = dict.fromkeys(Orientation, None)
                self._save()
                return None

            # If the pre-computed choice for this orientation is still valid, honour it.
            if self._next_for.get(orientation) not in ready_names:
                # Pre-computed choice is stale or absent — recompute all orientations.
                self._precompute_all_locked(ready)
                self._save()
            precomputed = self._next_for.get(orientation)
            if not labels:
                return precomputed

            by_name = {r.name: r for r in ready}
            if precomputed is not None and matches_labels(by_name[precomputed].labels, labels):
                return precomputed
            eligible = [
                r
                for r in self._eligible_for(ready, orientation)
                if matches_labels(r.labels, labels)
            ]
            return self._least_shown_locked(eligible)

    def mark_served(self, name: str) -> None:
        """Bump rotation pointer and stats. Attributes elapsed time to the
        previously-served image. Pre-computes the next image for all orientations
        so the UI reflects the upcoming choice immediately."""
        with self._lock:
            now = time.time()
            self._attribute_show_time(now)

            cur = self._stats.get(name) or ServeStats(0, None, 0, 0.0)
            self._stats[name] = ServeStats(
                show_index=cur.show_index + 1,
                last_served_at=now,
                total_show_count=cur.total_show_count + 1,
                total_show_minutes=cur.total_show_minutes,
            )
            self._last_served = (name, now)
            # Consumed — recompute the next image for all orientations immediately.
            ready = [r for r in self._manager.list() if r.convert_status == ConvertStatus.OK]
            ready_names = {r.name for r in ready}
            self._reconcile(ready_names)
            self._precompute_all_locked(ready)
            self._save()

    # ── Stats retrieval ──────────────────────────────────────────

    def stats(self) -> dict[str, ServeStats]:
        with self._lock:
            return dict(self._stats)

    def stats_for(self, name: str) -> ServeStats | None:
        with self._lock:
            return self._stats.get(name)

    def last_served(self) -> tuple[str, float] | None:
        with self._lock:
            return self._last_served

    def peek_next(self, orientation: Orientation) -> str | None:
        """Return the pre-determined next image for the given orientation without consuming it."""
        with self._lock:
            return self._next_for.get(orientation)

    def has_eligible(self, orientation: Orientation, labels: frozenset[str]) -> bool:
        """Whether any ready image passes both the orientation and label filters."""
        with self._lock:
            ready = [r for r in self._manager.list() if r.convert_status == ConvertStatus.OK]
            return any(
                matches_labels(r.labels, labels) for r in self._eligible_for(ready, orientation)
            )

    def set_next(self, name: str) -> None:
        """Force a specific image to be served next (overrides rotation order).

        Raises ValueError if the image is not currently ready to serve.
        """
        logger.info("Pinning next image: %r", name)
        with self._lock:
            ready = {r.name for r in self._manager.list() if r.convert_status == ConvertStatus.OK}
            if name not in ready:
                raise ValueError(f"Image {name!r} is not ready to serve")
            # Override all orientation slots to the forced image (it will be
            # filtered by orientation at serve time if a filter is active).
            for o in Orientation:
                self._next_for[o] = name
            self._save()

    # ── Screen identity (sid keyed by name + MAC) ────────────────

    def _resolve_sid_locked(self, name: str | None, mac: str | None) -> str | None:
        """Find an existing record's sid by MAC (preferred) or name. None if unknown."""
        if mac and mac in self._by_mac:
            return self._by_mac[mac]
        if name and name in self._by_name:
            sid = self._by_name[name]
            # If that record is already bound to a DIFFERENT MAC, the caller's
            # device merely shares the (supposedly unique) name — don't let it
            # hijack the other device's record (and its calibration).
            existing = self._screens.get(sid)
            if mac and existing is not None and existing.mac and existing.mac != mac:
                return None
            return sid
        return None

    def _unique_name_locked(self, name: str) -> str:
        """``name``, or ``name-2``, ``name-3``... if another record already has it."""
        if name not in self._by_name:
            return name
        n = 2
        while f"{name}-{n}" in self._by_name:
            n += 1
        return f"{name}-{n}"

    def _resolve_or_create_sid_locked(self, name: str, mac: str | None) -> str:
        """Return the sid for (name, MAC), creating a record and reconciling the
        name/MAC indexes as needed.

        The server owns the name of any screen it knows: a device found by MAC
        keeps its record's name whatever it reports (the name is sent back and
        the device adopts it; change it with rename_screen, or remove the record
        to let the device's own name back in). A device seen for the first time
        is named after what it reports, made unique when another device already
        has that name. A record first seen by name adopts a MAC the moment the
        device reports one."""
        sid = self._resolve_sid_locked(name, mac)
        if sid is None:
            self._sid_seq += 1
            sid = str(self._sid_seq)
            # Without a MAC the name is the only key, so it can't be changed.
            name = self._unique_name_locked(name) if mac else name
            self._screens[sid] = ScreenTelemetryEntry(
                name=name,
                ip="",
                request_count=0,
                last_seen_at=0.0,
                last_sleep_seconds=None,
                last_served=None,
                battery_mv=None,
                battery_seen_at=None,
                frame_state=None,
                last_log="",
                last_log_at=0.0,
                firmware_version=None,
                firmware_build=None,
                mac=mac,
            )
        # A first-seen MAC attaches mac->sid.
        entry = self._screens[sid]
        if mac and entry.mac != mac:
            self._screens[sid] = replace(entry, mac=mac)
        self._by_name[entry.name] = sid
        if mac:
            self._by_mac[mac] = sid
        return sid

    def identify(
        self,
        name: str,
        mac: str | None,
        model: str | None = None,
        frame_state: dict | None = None,
    ) -> str:
        """The name the server knows this device by, registering it if new.

        This is the name to use for everything about the request and to send
        back to the device (see _resolve_or_create_sid_locked for who wins)."""
        with self._lock:
            prior = self._resolve_sid_locked(name, mac)
            if prior and model:
                entry = self._screens[prior]
                known = entry.screen_model
                if known and known != model and "bigme_f13" in (known, model):
                    raise ValueError("Screen model conflicts with the registered device")
                # Name-only guarded firmware can still check in after a downgrade,
                # but a name is never authority for a pinned frame's OTA receipt.
                if (
                    known == "bigme_f13"
                    and entry.mac
                    and not mac
                    and frame_state
                    and ("ota_trial" in frame_state or advertises_ota(frame_state, model))
                ):
                    raise ValueError("F13 OTA check-in requires the registered screen MAC")
            sid = self._resolve_or_create_sid_locked(name, mac)
            self._save()
            return self._screens[sid].name

    def rename_screen(self, name: str, new_name: str) -> None:
        """Rename the screen called ``name``. Takes effect on the server at once;
        the device learns it from the next response and saves it. The record is
        keyed by MAC, so history, settings and calibration stay with it.

        Raises KeyError if the screen is unknown, ValueError if another screen
        already has ``new_name``. The caller validates the name itself
        (screen_headers.screen_name_valid) and that the screen has a MAC."""
        with self._lock:
            sid = self._resolve_sid_locked(name, None)
            if sid is None:
                raise KeyError(name)
            if new_name == name:
                return
            if new_name in self._by_name:
                raise ValueError(f"name {new_name!r} is already used by another screen")
            logger.info("Renaming screen %r -> %r", name, new_name)
            self._screens[sid] = replace(self._screens[sid], name=new_name)
            del self._by_name[name]
            self._by_name[new_name] = sid
            self._save()

    def resolve(self, name: str | None = None, mac: str | None = None) -> str | None:
        """Public lookup: the sid for a screen addressed by name or MAC, or None."""
        with self._lock:
            return self._resolve_sid_locked(name, mac)

    def cal_seed_for(self, name: str | None = None, mac: str | None = None) -> tuple[int, int]:
        """The (mean_ppm, sample_count) drift seed pinned to this device, resolved
        by name or MAC. (0, 0) when the device is unknown or has no mean yet — the
        firmware treats a zero sample count as 'nothing to adopt'."""
        with self._lock:
            sid = self._resolve_sid_locked(name, mac)
            if sid is None:
                return (0, 0)
            e = self._screens[sid]
            if e.cal_mean_ppm is None or e.cal_samples <= 0:
                return (0, 0)
            return (round(e.cal_mean_ppm), e.cal_samples)

    # ── Screen telemetry ─────────────────────────────────────────

    def record_screen_call(
        self,
        screen_name: str,
        screen_ip: str,
        sleep_seconds: int,
        served_name: str | None,
        battery_mv: int | None,
        frame_state: dict | None,
        log: str | None = None,
        firmware_version: str | None = None,
        firmware_build: str | None = None,
        screen_model: str | None = None,
        mac: str | None = None,
        cal_ppm: int | None = None,
        ota_version: str | None = None,
    ) -> str:
        """Record one screen check-in. Resolves (or creates) the record by MAC or
        name, folds any reported cal_ppm into the pinned long-term mean, and
        returns the record's sid."""
        with self._lock:
            now = time.time()
            sid = self._resolve_or_create_sid_locked(screen_name, mac)
            existing = self._screens.get(sid)
            req_count = (existing.request_count + 1) if existing else 1

            # Fold a reported correction into the long-term mean (the cold-start
            # seed). cal_ppm is emitted only by a calibrated device, so every
            # value here is a real measurement, never a placeholder 0.
            cal_mean = existing.cal_mean_ppm if existing else None
            cal_n = existing.cal_samples if existing else 0
            if cal_ppm is not None:
                if cal_mean is None:
                    cal_mean = float(cal_ppm)
                else:
                    cal_mean = (1.0 - _CAL_MEAN_ALPHA) * cal_mean + _CAL_MEAN_ALPHA * cal_ppm
                cal_n += 1
            last_cal_ppm = (
                cal_ppm if cal_ppm is not None else (existing.cal_ppm if existing else None)
            )

            # Frame-state may carry a more reliable battery reading.
            if frame_state and isinstance(frame_state.get("bat_mv"), (int, float)):
                fs_mv = parse_battery_header(str(int(frame_state["bat_mv"])))
                if fs_mv is not None:
                    battery_mv = fs_mv

            bat_mv_value = existing.battery_mv if existing else None
            bat_seen = existing.battery_seen_at if existing else None
            if battery_mv is not None and battery_mv > 0:
                bat_mv_value = int(battery_mv)
                bat_seen = now

            fs_with_meta = None
            if frame_state:
                fs_with_meta = dict(frame_state)
                clk_now = frame_state.get("clk_now")
                if isinstance(clk_now, (int, float)) and clk_now > 0:
                    fs_with_meta["clk_drift_s"] = int(clk_now - now)
                fs_with_meta["seen_at"] = now

            last_log = existing.last_log if existing else ""
            last_log_at = existing.last_log_at if existing else 0.0
            if log:
                last_log = log
                last_log_at = now

            model = screen_model or (existing.screen_model if existing else None)

            self._screens[sid] = ScreenTelemetryEntry(
                name=self._screens[sid].name,  # the server's name, not the reported one
                ip=screen_ip,
                request_count=req_count,
                last_seen_at=now,
                last_sleep_seconds=int(sleep_seconds),
                last_served=served_name
                if served_name is not None
                else (existing.last_served if existing else None),
                battery_mv=bat_mv_value,
                battery_seen_at=bat_seen,
                # Capabilities belong to the current firmware, not a previous boot.
                frame_state=fs_with_meta,
                last_log=last_log,
                last_log_at=last_log_at,
                firmware_version=firmware_version
                or (existing.firmware_version if existing else None),
                firmware_build=firmware_build or (existing.firmware_build if existing else None),
                mac=(mac or (existing.mac if existing else None)),
                mac_reported=mac is not None,
                cal_ppm=last_cal_ppm,
                cal_mean_ppm=cal_mean,
                cal_samples=cal_n,
                # A receipt below can clear an earlier error on this same poll.
                ota_error=existing.ota_error if existing else None,
                ota_error_at=existing.ota_error_at if existing else None,
                screen_model=model,
            )
            self._observe_ota_locked(sid, firmware_version, ota_version)
            self._save()
            return sid

    def screens(self) -> dict[str, ScreenTelemetryEntry]:
        """Telemetry keyed by screen NAME (the display handle). Storage is
        sid-keyed internally; this projects to the name view callers expect."""
        with self._lock:
            return {e.name: e for e in self._screens.values()}

    def known_models(self) -> set[str]:
        """Set of distinct hardware models across all screens seen so far.

        Only screens that have self-identified via X-Screen-Model contribute;
        screens with no reported model are omitted.  The image manager uses
        this to decide which per-model binaries to render.
        """
        with self._lock:
            return {t.screen_model for t in self._screens.values() if t.screen_model is not None}

    def get_screen(self, name: str) -> ScreenTelemetryEntry | None:
        """The latest immutable telemetry for one screen, or None if unseen."""
        with self._lock:
            sid = self._resolve_sid_locked(name, None)
            return self._screens.get(sid) if sid else None

    def get_screen_model(self, name: str) -> str | None:
        """The hardware model a screen last self-identified as, or None if unseen."""
        entry = self.get_screen(name)
        return entry.screen_model if entry else None

    # ── OTA: per-screen update request + migration errors ─────────

    def set_ota_pending(
        self,
        name: str,
        enabled: bool,
        reflash: bool = False,
        *,
        f13_target: str | None = None,
        replace_factory_mac: str | None = None,
    ) -> None:
        """Set/clear the 'update firmware on next refresh' flag.

        ``reflash=True`` marks a same-version re-flash (device already on the
        target version) — signalled one-shot, since success can't be confirmed
        by a version change. Otherwise it's an upgrade: signalled repeatedly
        until the device reports the target version, capped by ota_signal_for.
        """
        logger.info("OTA pending for %r -> %s (reflash=%s)", name, enabled, reflash)
        with self._lock:
            if enabled:
                sid = self._resolve_sid_locked(name, None)
                if replace_factory_mac is not None and not f13_target:
                    raise ValueError("Factory replacement requires an F13 target")
                if f13_target:
                    if sid is None:
                        raise ValueError("F13 is no longer registered under this name")
                    entry = self._screens[sid]
                    if entry.screen_model != "bigme_f13" or not entry.ota_capable:
                        raise ValueError("F13 is not advertising OTA support")
                    if sid in self._f13_trials:
                        raise ValueError("F13 is awaiting boot confirmation")
                    if entry.ota_oem and replace_factory_mac is None:
                        raise ValueError("Set replace_factory to true to replace the factory app")
                    if replace_factory_mac is not None and (
                        not entry.ota_oem or entry.mac != replace_factory_mac
                    ):
                        raise ValueError("Factory replacement does not match this F13")
                if sid is None:
                    sid = self._resolve_or_create_sid_locked(name, None)
                self._clear_ota_pending_locked(sid)
                if f13_target:
                    self._f13_targets[sid] = f13_target
                    if replace_factory_mac is not None:
                        self._f13_factory[sid] = {"mac": replace_factory_mac, "target": f13_target}
                self._ota_pending.add(sid)
                if reflash:
                    self._ota_reflash.add(sid)
                self._ota_attempts[sid] = 0
            else:
                sid = self._resolve_sid_locked(name, None)
                if sid is not None:
                    self._clear_ota_pending_locked(sid)
            try:
                self._save()
            except OSError:
                # A failed scheduling request must not leave live consent.
                if sid is not None and sid in self._f13_factory:
                    self._clear_ota_pending_locked(sid)
                raise

    def is_ota_pending(self, name: str) -> bool:
        """Whether the screen is flagged to update on its next refresh (no consume)."""
        with self._lock:
            sid = self._resolve_sid_locked(name, None)
            return sid is not None and sid in self._ota_pending

    def is_awaiting_ota_confirmation(self, name: str) -> bool:
        with self._lock:
            sid = self._by_name.get(name)
            return sid is not None and sid in self._f13_trials

    def _fail_ota_locked(self, sid: str, message: str) -> None:
        entry = self._screens[sid]
        logger.error("OTA failed for %r: %s", entry.name, message)
        self._clear_ota_pending_locked(sid)
        self._screens[sid] = replace(entry, ota_error=message, ota_error_at=time.time())

    def _observe_ota_locked(self, sid: str, reported: str | None, selected: str | None) -> None:
        """Process receipts on every check-in, including scheduled KEEP responses.

        Use this request's version, not telemetry's last-known version. The
        library selection may change while a candidate is booting.
        """
        entry = self._screens[sid]
        target = self._f13_targets.get(sid)
        if target:
            if entry.screen_model != "bigme_f13" or not entry.mac_reported:
                self._clear_ota_pending_locked(sid)
                return
            if sid in self._f13_trials:
                if reported and (reported != target or entry.ota_oem):
                    self._fail_ota_locked(sid, f"OTA rollback from {target} to {reported}")
                    return
                if not reported or not entry.ota_capable:
                    return
            elif not entry.ota_capable:
                if (
                    self._ota_attempts.get(sid, 0) > 0
                    and reported == target
                    and reports_f13_trial(entry.frame_state)
                ):
                    self._f13_factory.pop(sid, None)
                    self._f13_trials.add(sid)
                else:
                    # Conversion/guarded firmware is not a trial receipt.
                    self._clear_ota_pending_locked(sid)
                return
            elif entry.ota_oem != (sid in self._f13_factory):
                # A paired update can never become a factory replacement.
                # After a first OTA we can also see the confirmed pair directly
                # if the trial receipt was lost.
                if entry.ota_oem or reported != target or not self._ota_attempts.get(sid):
                    self._fail_ota_locked(sid, "F13 factory slot changed; schedule a new update")
                    return
            elif entry.ota_oem and selected != target:
                self._fail_ota_locked(sid, f"Firmware selection changed during OTA to {target}")
                return
            elif entry.ota_oem and reported == target and self._ota_attempts.get(sid):
                self._fail_ota_locked(sid, "F13 still reports the factory app after the update")
                return
            elif sid in self._ota_reflash and reported and reported != target:
                self._fail_ota_locked(sid, f"Expected {target} for reflash but found {reported}")
                return
            elif (
                selected
                and selected != target
                and (reported != target or not self._ota_attempts.get(sid))
            ):
                self._fail_ota_locked(sid, f"Firmware selection changed during OTA to {target}")
                return
        elif entry.screen_model == "bigme_f13":
            if sid in self._ota_pending:
                # Stale, unbound work from a previous server or guarded build.
                self._clear_ota_pending_locked(sid)
            if not entry.ota_capable:
                return

        if not reported or reported != (target or selected):
            return
        # An unsent reflash already matches the target. On F13 the one
        # signal stays pending until a subsequent confirmed boot.
        if sid in self._ota_reflash:
            if target and not self._ota_attempts.get(sid):
                return
            if target:
                self._clear_ota_pending_locked(sid)
        elif sid in self._ota_pending:
            self._clear_ota_pending_locked(sid)
        if entry.ota_error is not None:
            self._screens[sid] = replace(entry, ota_error=None, ota_error_at=None)

    def ota_signal_for(
        self,
        sid: str,
        model: str,
        mac: str | None,
        version: str,
        max_attempts: int,
        *,
        replace_factory: bool = False,
    ) -> bool:
        """Consume one signal for a successful image poll, never a KEEP.

        Use the check-in's stable sid, not a name that could have been
        reassigned while the response was being prepared.
        """
        with self._lock:
            if sid not in self._ota_pending or sid in self._f13_trials:
                return False
            entry = self._screens[sid]
            if entry.screen_model != model or not entry.ota_capable:
                return False
            # Match both the poll being answered and the latest telemetry:
            # another check-in may have arrived while serving the image.
            if replace_factory != entry.ota_oem or replace_factory != (sid in self._f13_factory):
                return False
            if model == "bigme_f13" and (
                not mac or mac != entry.mac or version != self._f13_targets.get(sid)
            ):
                return False
            reflash = sid in self._ota_reflash
            if reflash and model != "bigme_f13":
                return self.take_ota_pending(entry.name)
            attempts = self._ota_attempts.get(sid, 0)
            if model == "bigme_f13" and attempts:
                self._fail_ota_locked(
                    sid,
                    f"OTA to {version} was already signalled; inspect the frame before retrying",
                )
                self._save()
                return False
            if attempts >= max_attempts:
                self._fail_ota_locked(
                    sid, f"OTA to {version} did not take after {max_attempts} attempts"
                )
                self._save()
                return False
            self._ota_attempts[sid] = attempts + 1
            self._save()
            return True

    def clear_ota_pending(self, name: str) -> None:
        """Clear the pending flag + retry state (on confirmed success or give-up)."""
        with self._lock:
            sid = self._resolve_sid_locked(name, None)
            if sid is not None and (sid in self._ota_pending or sid in self._ota_attempts):
                self._clear_ota_pending_locked(sid)
                self._save()

    def take_ota_pending(self, name: str) -> bool:
        """Consume the pending flag: returns True once, then clears it (one-shot)."""
        with self._lock:
            sid = self._resolve_sid_locked(name, None)
            if sid is not None and sid in self._ota_pending:
                self._clear_ota_pending_locked(sid)
                self._save()
                return True
            return False

    def _clear_ota_pending_locked(self, sid: str) -> None:
        self._ota_pending.discard(sid)
        self._ota_reflash.discard(sid)
        self._ota_attempts.pop(sid, None)
        self._f13_targets.pop(sid, None)
        self._f13_factory.pop(sid, None)
        self._f13_trials.discard(sid)

    def get_screen_firmware_version(self, name: str) -> str | None:
        """The screen's currently-running firmware version. Prefers the value from
        the X-Firmware-Version header (same source serve_binary compares against),
        falling back to the frame-state fw field."""
        with self._lock:
            sid = self._resolve_sid_locked(name, None)
            t = self._screens.get(sid) if sid else None
            if t is None:
                return None
            if t.firmware_version:
                return t.firmware_version
            if t.frame_state and isinstance(t.frame_state.get("fw"), str):
                return t.frame_state["fw"]
            return None

    def record_ota_error(self, name: str, msg: str) -> None:
        """Record an OTA config-migration failure on the screen's record.

        Creates a minimal entry if the screen is otherwise unknown so the error
        is never lost. A non-None ``ota_error`` signals a should-never-happen bug.
        """
        logger.error("OTA config migration failed for %r: %s", name, msg)
        with self._lock:
            now = time.time()
            sid = self._resolve_or_create_sid_locked(name, None)
            self._screens[sid] = replace(self._screens[sid], ota_error=msg, ota_error_at=now)
            self._save()

    def clear_ota_error(self, name: str) -> None:
        """Clear any recorded OTA error for the screen (idempotent)."""
        with self._lock:
            sid = self._resolve_sid_locked(name, None)
            if sid is None:
                return
            existing = self._screens.get(sid)
            if existing is not None and existing.ota_error is not None:
                self._screens[sid] = replace(existing, ota_error=None, ota_error_at=None)
                self._save()

    def remove_screen(self, name: str) -> None:
        """Remove a screen's telemetry, config, OTA state, and name/MAC indexes.

        Idempotent — silently does nothing if the name is not known.
        The screen can re-register itself the next time it connects.
        """
        logger.info("Removing screen telemetry: %r", name)
        with self._lock:
            sid = self._resolve_sid_locked(name, None)
            if sid is None:
                return
            self._screens.pop(sid, None)
            self._screen_configs.pop(sid, None)
            self._clear_ota_pending_locked(sid)
            self._by_name = {n: s for n, s in self._by_name.items() if s != sid}
            self._by_mac = {m: s for m, s in self._by_mac.items() if s != sid}
            self._save()

    # ── Per-screen config ─────────────────────────────────────────

    def get_screen_config(self, name: str) -> ScreenConfig:
        """Return the full config for a screen (default ScreenConfig if not set)."""
        with self._lock:
            sid = self._resolve_sid_locked(name, None)
            if sid is None:
                return ScreenConfig()
            return self._screen_configs.get(sid, ScreenConfig())

    def set_screen_config(self, name: str, config: ScreenConfig) -> None:
        """Persist the full config for a screen."""
        with self._lock:
            sid = self._resolve_or_create_sid_locked(name, None)
            self._screen_configs[sid] = config
            self._save()

    # ── Internals ────────────────────────────────────────────────

    def _atomic_write_json(self, payload: dict) -> None:
        atomic_write_json(self._db_path, payload)

    def _precompute_all_locked(self, ready: list[ImageRecord]) -> None:
        """Pre-compute the next image for every orientation value.

        NEUTRAL = unfiltered (best across all images).
        LANDSCAPE/PORTRAIT = best among images matching that orientation filter.
        Must be called under self._lock.
        """
        for orientation in Orientation:
            eligible = self._eligible_for(ready, orientation)
            self._next_for[orientation] = self._least_shown_locked(eligible)

    @staticmethod
    def _eligible_for(ready: list[ImageRecord], orientation: Orientation) -> list[ImageRecord]:
        if orientation == Orientation.NEUTRAL:
            return ready
        return [r for r in ready if r.matches_orientation_filter(orientation)]

    def _least_shown_locked(self, eligible: list[ImageRecord]) -> str | None:
        if not eligible:
            return None
        # Pick the least-shown index, then break ties randomly rather
        # than alphabetically — new uploads keep re-tying the least-shown
        # images (see _reconcile), so a name-sorted tie-break would
        # replay the same prefix first every time.
        min_idx = min(self._stats[r.name].show_index for r in eligible)
        tied = [r.name for r in eligible if self._stats[r.name].show_index == min_idx]
        return random.choice(tied)  # noqa: S311 — rotation fairness, not crypto

    def _reconcile(self, ready_names: set[str]) -> None:
        # Drop orphans.
        for name in list(self._stats.keys()):
            if name not in ready_names and name not in {r.name for r in self._manager.list()}:
                del self._stats[name]

        # Add fresh entries. A genuinely new image joins the rotation tied with
        # whatever is currently least-shown — not at an index below everyone
        # (which would let it monopolise the rotation until it caught up), and
        # not by flattening every index back to 1. Flattening erased how far the
        # current cycle had progressed, so images already served this cycle were
        # dropped back level with the laggards and could jump the queue again on
        # the next upload — the same reset that made the old alphabetical
        # tie-break unfair. Instead, normalise existing indices down to their
        # minimum (keeping the pointer bounded and each image's position within
        # the cycle) and drop the new image in at that minimum.
        currently_known = set(self._stats.keys())
        truly_new = ready_names - currently_known
        if truly_new and self._stats:
            base = min(s.show_index for s in self._stats.values())
            if base > 0:
                for n in list(self._stats.keys()):
                    self._stats[n] = replace(
                        self._stats[n], show_index=self._stats[n].show_index - base
                    )
        for name in truly_new:
            self._stats[name] = ServeStats(0, None, 0, 0.0)

    def _attribute_show_time(self, now: float) -> None:
        if self._last_served is None:
            return
        prev_name, prev_time = self._last_served
        elapsed_min = (now - prev_time) / 60.0
        if not (0 < elapsed_min < 60 * 24 * 30):  # sanity bound
            return
        cur = self._stats.get(prev_name)
        if cur is None:
            return
        self._stats[prev_name] = replace(
            cur,
            total_show_minutes=cur.total_show_minutes + elapsed_min,
        )

    def _load(self) -> None:
        if not self._db_path.exists():
            return
        try:
            with open(self._db_path) as f:
                data = json.load(f)
        except (json.JSONDecodeError, OSError) as e:
            logger.warning("Failed to load %s: %s (starting empty)", _DB_FILENAME, e)
            return
        for name, blob in data.get("by_name", {}).items():
            try:
                self._stats[name] = ServeStats.from_dict(blob)
            except (KeyError, TypeError, ValueError) as e:
                logger.warning("Skipping malformed serve stats for %r: %s", name, e)

        # Screen records are sid-keyed in schema >= 2. Schema 1 (or missing) is
        # the legacy name-keyed layout: assign a sid to each name on load so old
        # deployments migrate transparently on first read.
        schema = int(data.get("schema", 1))
        if schema >= 2:
            self._load_screens_v2(data)
        else:
            self._load_screens_legacy(data)

        ls = data.get("last_served")
        if isinstance(ls, dict) and "name" in ls and "served_at" in ls:
            try:
                self._last_served = (ls["name"], float(ls["served_at"]))
            except (TypeError, ValueError):
                pass
        # Load next_for; migrate from old "next_image" key if needed.
        next_for_raw = data.get("next_for")
        if isinstance(next_for_raw, dict):
            for o in Orientation:
                val = next_for_raw.get(o.value)
                self._next_for[o] = val if isinstance(val, str) else None
        else:
            old_next = data.get("next_image")
            if isinstance(old_next, str):
                self._next_for[Orientation.NEUTRAL] = old_next

    def _rebuild_indexes_locked(self) -> None:
        """Rebuild name->sid and mac->sid from the loaded records, and set the
        sid sequence past the highest numeric sid seen."""
        self._by_name = {}
        self._by_mac = {}
        max_sid = 0
        for sid, e in self._screens.items():
            if e.name:
                self._by_name[e.name] = sid
            if e.mac:
                self._by_mac[e.mac] = sid
            if sid.isdigit():
                max_sid = max(max_sid, int(sid))
        self._sid_seq = max(self._sid_seq, max_sid)

    def _load_screens_v2(self, data: dict) -> None:
        self._sid_seq = int(data.get("sid_seq", 0))
        for sid, blob in data.get("screens", {}).items():
            try:
                self._screens[sid] = ScreenTelemetryEntry.from_dict(blob)
            except (KeyError, TypeError, ValueError) as e:
                logger.warning("Skipping malformed telemetry entry %r: %s", sid, e)
        for sid, blob in data.get("screen_configs", {}).items():
            try:
                self._screen_configs[sid] = ScreenConfig.from_dict(blob)
            except (KeyError, TypeError, ValueError) as e:
                logger.warning("Skipping malformed screen config for %r: %s", sid, e)
        pending = data.get("ota_pending")
        if isinstance(pending, list):
            self._ota_pending = {s for s in pending if isinstance(s, str)}
        reflash = data.get("ota_reflash")
        if isinstance(reflash, list):
            self._ota_reflash = {s for s in reflash if isinstance(s, str)} & self._ota_pending
        attempts = data.get("ota_attempts")
        if isinstance(attempts, dict):
            self._ota_attempts = {
                s: v for s, v in attempts.items() if isinstance(s, str) and isinstance(v, int)
            }
        for sid, target in data.get("f13_ota_targets", {}).items():
            entry = self._screens.get(sid)
            if (
                sid in self._ota_pending
                and entry
                and entry.screen_model == "bigme_f13"
                and entry.mac
                and isinstance(target, str)
                and target
            ):
                self._f13_targets[sid] = target
        self._f13_trials = self._f13_targets.keys() & data.get("f13_ota_trials", [])
        factory = data.get("f13_ota_factory")
        if isinstance(factory, dict):
            for sid, consent in factory.items():
                target = self._f13_targets.get(sid)
                if not target or sid in self._f13_trials:
                    continue
                entry = self._screens[sid]
                if entry.ota_oem and consent == {"mac": entry.mac, "target": target}:
                    self._f13_factory[sid] = consent
                else:
                    self._clear_ota_pending_locked(sid)
        self._rebuild_indexes_locked()

    def _load_screens_legacy(self, data: dict) -> None:
        """Migrate the old name-keyed layout: assign each screen name a sid."""
        for name, blob in data.get("screens", {}).items():
            try:
                entry = ScreenTelemetryEntry.from_dict(blob)
            except (KeyError, TypeError, ValueError) as e:
                logger.warning("Skipping malformed telemetry entry %r: %s", name, e)
                continue
            sid = self._resolve_or_create_sid_locked(name, entry.mac)
            self._screens[sid] = replace(entry, name=name)
        for name, blob in data.get("screen_configs", {}).items():
            try:
                cfg = ScreenConfig.from_dict(blob)
            except (KeyError, TypeError, ValueError) as e:
                logger.warning("Skipping malformed screen config for %r: %s", name, e)
                continue
            self._screen_configs[self._resolve_or_create_sid_locked(name, None)] = cfg
        pending = data.get("ota_pending")
        if isinstance(pending, list):
            self._ota_pending = {
                self._resolve_or_create_sid_locked(n, None) for n in pending if isinstance(n, str)
            }
        reflash = data.get("ota_reflash")
        if isinstance(reflash, list):
            self._ota_reflash = {
                self._resolve_or_create_sid_locked(n, None) for n in reflash if isinstance(n, str)
            } & self._ota_pending
        attempts = data.get("ota_attempts")
        if isinstance(attempts, dict):
            self._ota_attempts = {
                self._resolve_or_create_sid_locked(n, None): v
                for n, v in attempts.items()
                if isinstance(n, str) and isinstance(v, int)
            }

    def _save(self) -> None:
        payload = {
            "version": 1,
            "schema": 2,
            "sid_seq": self._sid_seq,
            "next_for": {o.value: self._next_for.get(o) for o in Orientation},
            "last_served": (
                {"name": self._last_served[0], "served_at": self._last_served[1]}
                if self._last_served
                else None
            ),
            "by_name": {n: s.to_dict() for n, s in self._stats.items()},
            "screens": {sid: t.to_dict() for sid, t in self._screens.items()},
            "screen_configs": {sid: c.to_dict() for sid, c in self._screen_configs.items()},
            "ota_pending": sorted(self._ota_pending),
            "ota_reflash": sorted(self._ota_reflash),
            "ota_attempts": dict(self._ota_attempts),
            "f13_ota_targets": self._f13_targets,
            "f13_ota_factory": self._f13_factory,
            "f13_ota_trials": sorted(self._f13_trials),
        }
        self._atomic_write_json(payload)
