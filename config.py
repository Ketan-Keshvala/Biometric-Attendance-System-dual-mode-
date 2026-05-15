"""
config.py — Central configuration for the Face Attendance Server.
Edit the values below to match your environment before running.
"""

from dataclasses import dataclass, field


@dataclass(frozen=True)
class _Config:
    # ──────────────────────────────────────────
    # Network — must match ESP32 FACE_TRIGGER_URL
    # ──────────────────────────────────────────
    HOST: str = "0.0.0.0"     # listen on all interfaces
    PORT: int = 5000           # must match ESP32 FACE_LAPTOP_TRIGGER_URL port

    # ──────────────────────────────────────────
    # Google Apps Script
    # ──────────────────────────────────────────
    SCRIPT_URL: str = (
        "https://script.google.com/macros/s/"
        "AKfycbw1wsktN5ujibbBHGgj0ZFXKWUdCuySQKPc-luprl9s5ePSIoHTUNmXTF-06Nqirj5e/exec"
    )
    DEVICE_NAME: str = "LaptopCam"      # appears in the DEVICE column of the sheet

    # ──────────────────────────────────────────
    # Face Recognition
    # ──────────────────────────────────────────
    KNOWN_FACES_DIR: str    = "known_faces"
    CAMERA_INDEX: int       = 0          # 0 = default webcam
    SESSION_TIMEOUT_S: int  = 60         # seconds before giving up on detection
    CONFIDENCE_THRESHOLD: float = 55.0  # minimum % confidence to accept a match
    COOLDOWN_MINUTES: int   = 1          # ignore same person within this window
    MULTI_FRAME_CONFIRM: int = 3         # consecutive hits before logging (reduces false positives)

    # ──────────────────────────────────────────
    # Performance
    # ──────────────────────────────────────────
    FRAME_SCALE: float    = 0.5          # resize factor — 0.5 = half res, faster
    DETECTION_MODEL: str  = "hog"        # "hog" = CPU (fast); "cnn" = GPU (accurate)
    ENCODING_JITTERS: int = 1            # higher = more accurate encoding, slower load

    # ──────────────────────────────────────────
    # Display
    # ──────────────────────────────────────────
    SHOW_PREVIEW: bool = True            # set False on headless / no-display systems
    WINDOW_TITLE: str  = "Face Attendance — press Q to cancel"
    SUCCESS_HOLD_S: float = 2.5          # seconds to hold the "logged" frame on screen


# Single global instance imported everywhere
CFG = _Config()
