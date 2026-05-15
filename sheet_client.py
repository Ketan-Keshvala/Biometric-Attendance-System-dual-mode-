"""
sheet_client.py — Posts attendance records to the Google Apps Script endpoint.

Matches the field names expected by AttendanceLogger.gs:
  name · source="face" · device · confidence · ts (ISO-8601)
"""

from __future__ import annotations

import logging
import time
from datetime import datetime, timezone
from typing import Optional

import requests

from config import CFG

log = logging.getLogger(__name__)

# Connection / read timeouts (seconds)
_TIMEOUT = (10, 20)


def post_attendance(
    name: str,
    confidence: float,
    timestamp: Optional[datetime] = None,
    seq: Optional[int] = None,
) -> bool:
    ts = (timestamp or datetime.now(timezone.utc)).strftime("%Y-%m-%dT%H:%M:%SZ")

    params: dict = {
        "name":       name,
        "source":     "face",
        "device":     CFG.DEVICE_NAME,
        "confidence": f"{confidence:.1f}",
        "ts":         ts,
    }
    if seq is not None:
        params["seq"] = seq

    # ↓↓↓ REPLACE everything below this line ↓↓↓
    for attempt in range(3):
        try:
            resp = requests.get(
                CFG.SCRIPT_URL,
                params=params,
                timeout=_TIMEOUT,
                allow_redirects=True,
            )
            resp.raise_for_status()
            body = resp.json()
            if body.get("ok"):
                log.info("[Sheet] Logged  name='%s'  conf=%.1f%%  ts=%s", name, confidence, ts)
                return True
            log.warning("[Sheet] Script returned ok=false: %s", body)
            return False
        except requests.exceptions.Timeout:
            log.warning("[Sheet] Timeout attempt %d/3 for '%s'.", attempt + 1, name)
            time.sleep(2)
        except requests.exceptions.ConnectionError as exc:
            log.error("[Sheet] Connection error: %s", exc)
            return False
        except requests.exceptions.HTTPError as exc:
            log.error("[Sheet] HTTP error %s: %s", exc.response.status_code, exc)
            return False
        except Exception as exc:
            log.error("[Sheet] Unexpected error: %s", exc)
            return False

    log.error("[Sheet] All 3 attempts timed out for '%s'.", name)
    return False


# ─────────────────────────────────────────────
#  Cooldown tracker  (in-process, no Redis needed)
# ─────────────────────────────────────────────

class CooldownTracker:
    """
    Prevents the same person being logged more than once per
    CFG.COOLDOWN_MINUTES window.
    """

    def __init__(self) -> None:
        self._last_logged: dict[str, float] = {}   # name → epoch seconds

    def is_allowed(self, name: str) -> bool:
        if name == "Unknown":
            return False
        now = time.monotonic()
        last = self._last_logged.get(name, 0.0)
        return (now - last) >= (CFG.COOLDOWN_MINUTES * 60)

    def mark(self, name: str) -> None:
        self._last_logged[name] = time.monotonic()

    def remaining_seconds(self, name: str) -> float:
        now  = time.monotonic()
        last = self._last_logged.get(name, 0.0)
        return max(0.0, (CFG.COOLDOWN_MINUTES * 60) - (now - last))
