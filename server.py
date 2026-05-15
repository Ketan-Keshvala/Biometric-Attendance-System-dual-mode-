"""
server.py — Flask HTTP server + recognition session manager.

ESP32 triggers:   GET  http://<this-laptop>:5000/start-face
Status check:     GET  http://<this-laptop>:5000/status
Health ping:      GET  http://<this-laptop>:5000/health
Reload faces:     GET  http://<this-laptop>:5000/reload-faces

Run:
    python server.py
"""

from __future__ import annotations

import logging
import sys
import threading
import time
from datetime import datetime, timezone
from enum import Enum, auto
from typing import Optional

import cv2
from flask import Flask, jsonify

from config import CFG
from face_engine import FaceEngine, draw_results, draw_status_bar, draw_success_overlay
from sheet_client import CooldownTracker, post_attendance

# ─────────────────────────────────────────────
#  Logging
# ─────────────────────────────────────────────
logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)-8s] %(name)s: %(message)s",
    datefmt="%H:%M:%S",
)
log = logging.getLogger("server")

# Suppress Flask's noisy request logger in production
logging.getLogger("werkzeug").setLevel(logging.WARNING)


# ─────────────────────────────────────────────
#  Session state
# ─────────────────────────────────────────────

class SessionState(Enum):
    IDLE    = auto()
    RUNNING = auto()
    SUCCESS = auto()
    TIMEOUT = auto()
    ERROR   = auto()


class SessionStatus:
    """Thread-safe status container shared between Flask and the session thread."""

    def __init__(self) -> None:
        self._lock   = threading.Lock()
        self._state  = SessionState.IDLE
        self._detail = ""               # last logged name or error message
        self._conf   = 0.0
        self._seq    = 0                # monotonic counter for dedup

    # ── write ─────────────────────────────────
    def set(self, state: SessionState, detail: str = "", conf: float = 0.0) -> None:
        with self._lock:
            self._state  = state
            self._detail = detail
            self._conf   = conf

    def next_seq(self) -> int:
        with self._lock:
            self._seq += 1
            return self._seq

    # ── read ──────────────────────────────────
    @property
    def state(self) -> SessionState:
        with self._lock:
            return self._state

    def as_dict(self) -> dict:
        with self._lock:
            return {
                "state":      self._state.name.lower(),
                "detail":     self._detail,
                "confidence": self._conf,
            }


# ─────────────────────────────────────────────
#  Recognition session (runs in background thread)
# ─────────────────────────────────────────────

class RecognitionSession:
    """
    Opens the webcam, runs face recognition until either:
      • a known face passes CFG.CONFIDENCE_THRESHOLD for
        CFG.MULTI_FRAME_CONFIRM consecutive frames, or
      • CFG.SESSION_TIMEOUT_S seconds elapse, or
      • the user presses Q in the preview window.
    """

    def __init__(
        self,
        engine: FaceEngine,
        cooldown: CooldownTracker,
        status: SessionStatus,
    ) -> None:
        self._engine   = engine
        self._cooldown = cooldown
        self._status   = status

    def run(self) -> None:
        log.info("[Session] Starting face recognition session.")
        self._status.set(SessionState.RUNNING, "Scanning…")

        cap = cv2.VideoCapture(CFG.CAMERA_INDEX)
        if not cap.isOpened():
            log.error("[Session] Cannot open camera index %d.", CFG.CAMERA_INDEX)
            self._status.set(SessionState.ERROR, "Camera unavailable")
            return

        cap.set(cv2.CAP_PROP_FRAME_WIDTH,  1280)
        cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 720)

        # consecutive hit counter per name
        hit_counts: dict[str, int] = {}
        t_start = time.monotonic()

        try:
            while True:
                elapsed = time.monotonic() - t_start

                # ── timeout ───────────────────────────
                if elapsed > CFG.SESSION_TIMEOUT_S:
                    log.info("[Session] Timed out after %.0fs.", elapsed)
                    self._status.set(SessionState.TIMEOUT, "No face recognised")
                    break

                ok, frame = cap.read()
                if not ok:
                    log.warning("[Session] Frame grab failed — retrying.")
                    time.sleep(0.05)
                    continue

                results = self._engine.recognise_frame(frame)

                # ── update hit counters ───────────────
                seen_names = {r.name for r in results if r.name != "Unknown"}
                # decay names not seen this frame
                for n in list(hit_counts.keys()):
                    if n not in seen_names:
                        hit_counts.pop(n, None)

                logged = False
                for r in results:
                    if r.name == "Unknown":
                        continue
                    hit_counts[r.name] = hit_counts.get(r.name, 0) + 1

                    if hit_counts[r.name] >= CFG.MULTI_FRAME_CONFIRM:
                        if self._cooldown.is_allowed(r.name):
                            self._do_log(frame, r.name, r.confidence)
                            logged = True
                            break
                        else:
                            rem = self._cooldown.remaining_seconds(r.name)
                            log.info(
                                "[Session] '%s' on cooldown (%.0fs remaining).", r.name, rem
                            )

                if logged:
                    break

                # ── preview window ────────────────────
                if CFG.SHOW_PREVIEW:
                    draw_results(frame, results)
                    remaining = CFG.SESSION_TIMEOUT_S - elapsed
                    bar = (
                        f"Scanning…  {remaining:.0f}s remaining"
                        if not results
                        else f"Detected: {', '.join(r.name for r in results)}"
                    )
                    draw_status_bar(frame, bar)
                    cv2.imshow(CFG.WINDOW_TITLE, frame)

                    key = cv2.waitKey(1) & 0xFF
                    if key == ord("q") or key == 27:   # Q or ESC
                        log.info("[Session] Cancelled by user.")
                        self._status.set(SessionState.TIMEOUT, "Cancelled by user")
                        break

        finally:
            cap.release()
            if CFG.SHOW_PREVIEW:
                cv2.destroyAllWindows()
            log.info("[Session] Session ended — state=%s", self._status.state.name)

    # ── private ───────────────────────────────

    def _do_log(self, frame, name: str, confidence: float) -> None:
        """Post to Google Sheet, update cooldown, show success overlay."""
        seq  = self._status.next_seq()
        ts   = datetime.now(timezone.utc)

        # Show success overlay immediately (responsive UI)
        if CFG.SHOW_PREVIEW:
            draw_success_overlay(frame, name, confidence)
            cv2.imshow(CFG.WINDOW_TITLE, frame)
            cv2.waitKey(1)

        ok = post_attendance(name, confidence, timestamp=ts, seq=seq)
        self._cooldown.mark(name)

        result_tag = "OK" if ok else "SHEET_ERROR"
        self._status.set(
            SessionState.SUCCESS,
            detail=name,
            conf=confidence,
        )
        log.info("[Session] Logged '%s'  conf=%.1f%%  sheet=%s", name, confidence, result_tag)

        # Hold the success frame on screen
        if CFG.SHOW_PREVIEW:
            time.sleep(CFG.SUCCESS_HOLD_S)


# ─────────────────────────────────────────────
#  Flask application
# ─────────────────────────────────────────────

app     = Flask(__name__)
engine  = FaceEngine()
cooldown = CooldownTracker()
status   = SessionStatus()
_session_lock = threading.Lock()   # prevent overlapping sessions


@app.get("/start-face")
def start_face():
    """
    Called by the ESP32 when option 10 (Face Attendance) is selected.
    Starts a recognition session in a background thread and returns
    immediately so the ESP32 HTTP call does not time out.
    """
    if status.state == SessionState.RUNNING:
        return jsonify({"ok": True, "status": "already_running"}), 200

    if not engine.ready:
        return jsonify({"ok": False, "error": "no_known_faces_loaded"}), 503

    if not _session_lock.acquire(blocking=False):
        return jsonify({"ok": True, "status": "starting"}), 200

    def _run():
        try:
            session = RecognitionSession(engine, cooldown, status)
            session.run()
        finally:
            _session_lock.release()

    t = threading.Thread(target=_run, name="recognition-session", daemon=True)
    t.start()
    log.info("[Flask] /start-face → session thread started.")
    return jsonify({"ok": True, "status": "started"}), 200


@app.get("/status")
def get_status():
    """Returns the current session state — useful for polling from ESP32 or browser."""
    return jsonify(status.as_dict()), 200


@app.get("/health")
def health():
    """Simple liveness probe."""
    return jsonify({
        "ok":           True,
        "known_faces":  sum(1 for _ in range(1)),   # triggers no encoding work
        "camera_index": CFG.CAMERA_INDEX,
        "port":         CFG.PORT,
    }), 200


@app.get("/reload-faces")
def reload_faces():
    """
    Hot-reload the known_faces directory without restarting the server.
    Call this after adding new face images.
    """
    if status.state == SessionState.RUNNING:
        return jsonify({"ok": False, "error": "session_in_progress"}), 409
    engine.reload()
    return jsonify({"ok": True, "message": "Face encodings reloaded."}), 200


# ─────────────────────────────────────────────
#  Entry point
# ─────────────────────────────────────────────

def _check_dependencies() -> None:
    try:
        import face_recognition  # noqa: F401
    except ImportError:
        log.error(
            "face_recognition not installed.\n"
            "  pip install face-recognition opencv-python flask requests"
        )
        sys.exit(1)


def _check_dependencies() -> None:
    try:
        from deepface import DeepFace  # noqa: F401
    except ImportError:
        log.error(
            "deepface not installed.\n"
            "  pip install deepface tf-keras opencv-python flask requests"
        )
        sys.exit(1)
        
def _check_known_faces() -> None:
    from pathlib import Path
    d = Path(CFG.KNOWN_FACES_DIR)
    if not d.exists():
        d.mkdir(parents=True)
        log.warning(
            "Created empty known_faces/ directory.\n"
            "  Add images named '<Person Name>.jpg' then restart or call /reload-faces."
        )

if __name__ == "__main__":
    _check_dependencies()
    _check_known_faces()

    log.info("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━")
    log.info("  Face Attendance Server")
    log.info("  Listening on  http://%s:%d", CFG.HOST, CFG.PORT)
    log.info("  ESP32 trigger http://0.0.0.0:%d/start-face", CFG.PORT)
    log.info("  Known faces   %s", CFG.KNOWN_FACES_DIR)
    log.info("  Confidence ≥  %.0f%%", CFG.CONFIDENCE_THRESHOLD)
    log.info("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━")

    if not engine.ready:
        log.warning("No known faces loaded — enrolment required before recognition will work.")

    # use_reloader=False is critical — reloader forks and breaks threading + camera
    app.run(host=CFG.HOST, port=CFG.PORT, debug=False, use_reloader=False, threaded=True)
