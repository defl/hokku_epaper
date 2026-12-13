from __future__ import annotations
from datetime import datetime, timedelta
from hokku.webserver.app_config import AppConfig

DEBUG_FAST_REFRESH_SECONDS = 180

def _sorted_wake_times(config: AppConfig) -> list[tuple[int, int]]:
    wake_times = [(int(str(t).zfill(4)[:2]), int(str(t).zfill(4)[2:])) for t in config.refresh_image_at_time]
    wake_times.sort()
    return wake_times

def active_schedule_slot(config: AppConfig, now: datetime | None = None) -> str | None:
    if config.debug_fast_refresh or getattr(config, "refresh_schedule_mode", "times") != "times":
        return None
    wake_times = _sorted_wake_times(config)
    grace_s = max(0, int(getattr(config, "early_wake_grace_seconds", 300)))
    if not wake_times or grace_s <= 0:
        return None
    cur = now or datetime.now().astimezone()
    for day_offset in (-1, 0, 1):
        base = cur + timedelta(days=day_offset)
        for h, m in wake_times:
            slot_dt = base.replace(hour=h, minute=m, second=0, microsecond=0)
            if abs((cur - slot_dt).total_seconds()) <= grace_s:
                return slot_dt.strftime("%Y-%m-%dT%H:%M")
    return None

def calculate_sleep_seconds(config: AppConfig) -> int:
    if config.debug_fast_refresh:
        return DEBUG_FAST_REFRESH_SECONDS
    if getattr(config, "refresh_schedule_mode", "times") == "interval":
        return max(60, max(1, int(getattr(config, "refresh_interval_minutes", 360))) * 60)
    now = datetime.now().astimezone()
    wake_times = _sorted_wake_times(config)
    if not wake_times:
        return 21600
    grace_s = max(0, int(getattr(config, "early_wake_grace_seconds", 300)))
    for h, m in wake_times:
        candidate = now.replace(hour=h, minute=m, second=0, microsecond=0)
        if candidate > now + timedelta(seconds=grace_s):
            return max(60, int((candidate - now).total_seconds()))
    h, m = wake_times[0]
    candidate = (now + timedelta(days=1)).replace(hour=h, minute=m, second=0, microsecond=0)
    return max(60, int((candidate - now).total_seconds()))

def format_duration_human(minutes: float) -> str:
    if minutes < 0: return "0m"
    if minutes < 60: return f"{int(minutes)}m"
    hours = minutes / 60
    if hours < 24:
        h, m = int(hours), int(minutes % 60)
        return f"{h}h {m}m" if m > 0 else f"{h}h"
    days = hours / 24
    if days < 30:
        d, h = int(days), int(hours % 24)
        return f"{d}d {h}h" if h > 0 else f"{d}d"
    if days < 365:
        mo, d = int(days / 30), int(days % 30)
        return f"{mo}mo {d}d" if d > 0 else f"{mo}mo"
    years, mo = int(days / 365), int((days % 365) / 30)
    return f"{years}y {mo}mo" if mo > 0 else f"{years}y"
