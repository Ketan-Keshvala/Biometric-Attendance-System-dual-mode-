"""
enroll.py — Interactive CLI helper to add new faces to known_faces/.

Usage:
    python enroll.py
    python enroll.py --name "Jane Smith" --source webcam
    python enroll.py --name "John Doe"   --source /path/to/photo.jpg

After running, restart server.py or call GET /reload-faces.
"""

from __future__ import annotations

import argparse
import logging
import shutil
import sys
import time
from pathlib import Path

import cv2

logging.basicConfig(level=logging.INFO, format="%(asctime)s  %(message)s", datefmt="%H:%M:%S")
log = logging.getLogger("enroll")

KNOWN_FACES_DIR = Path("known_faces")


def capture_from_webcam(name: str, camera_index: int = 0) -> Path | None:
    """
    Open the webcam, let the user press SPACE to capture, S to save.
    Returns the saved image path or None on cancel.
    """
    cap = cv2.VideoCapture(camera_index)
    if not cap.isOpened():
        log.error("Cannot open camera %d.", camera_index)
        return None

    cap.set(cv2.CAP_PROP_FRAME_WIDTH,  1280)
    cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 720)

    saved_path: Path | None = None
    snapshot: "np.ndarray | None" = None
    title = f"Enrol: {name}  |  SPACE = capture  S = save  Q = cancel"

    log.info("Camera open. Press SPACE to capture, S to save, Q to cancel.")

    while True:
        ok, frame = cap.read()
        if not ok:
            continue

        display = frame.copy()
        if snapshot is not None:
            display = snapshot.copy()
            cv2.putText(display, "Snapshot taken — press S to save or SPACE to retake",
                        (10, 30), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 255, 0), 2)
        else:
            cv2.putText(display, f"Enrol: {name}", (10, 30),
                        cv2.FONT_HERSHEY_SIMPLEX, 0.9, (0, 220, 255), 2)

        cv2.imshow(title, display)
        key = cv2.waitKey(1) & 0xFF

        if key == ord(" "):
            snapshot = frame.copy()
            log.info("Snapshot taken.")
        elif key == ord("s") and snapshot is not None:
            dest = _unique_path(name)
            cv2.imwrite(str(dest), snapshot)
            log.info("Saved → %s", dest)
            saved_path = dest
            break
        elif key == ord("q") or key == 27:
            log.info("Cancelled.")
            break

    cap.release()
    cv2.destroyAllWindows()
    return saved_path


def copy_from_file(name: str, source: str) -> Path | None:
    src = Path(source)
    if not src.is_file():
        log.error("File not found: %s", src)
        return None
    dest = _unique_path(name, suffix=src.suffix)
    shutil.copy2(src, dest)
    log.info("Copied %s → %s", src.name, dest)
    return dest


def _unique_path(name: str, suffix: str = ".jpg") -> Path:
    KNOWN_FACES_DIR.mkdir(parents=True, exist_ok=True)
    base = KNOWN_FACES_DIR / (name + suffix)
    if not base.exists():
        return base
    i = 2
    while True:
        candidate = KNOWN_FACES_DIR / f"{name}_{i}{suffix}"
        if not candidate.exists():
            return candidate
        i += 1


def verify_encoding(path: Path) -> bool:
    """Quick check that face_recognition can find a face in the saved image."""
    try:
        import face_recognition
        img = face_recognition.load_image_file(str(path))
        encs = face_recognition.face_encodings(img)
        if encs:
            log.info("Verification OK — 1 face detected in %s.", path.name)
            return True
        log.warning("No face detected in %s — please use a clear frontal photo.", path.name)
        return False
    except Exception as exc:
        log.error("Verification error: %s", exc)
        return False


def main() -> None:
    parser = argparse.ArgumentParser(description="Enrol a new face into known_faces/.")
    parser.add_argument("--name",   help="Person's full name (e.g. 'Jane Smith')")
    parser.add_argument("--source", default="webcam",
                        help="'webcam' (default) or path to an image file")
    parser.add_argument("--camera", type=int, default=0,
                        help="Camera index (default 0)")
    args = parser.parse_args()

    name = args.name or input("Enter person's full name: ").strip()
    if not name:
        log.error("Name cannot be empty.")
        sys.exit(1)

    source = args.source.strip()

    if source.lower() == "webcam":
        path = capture_from_webcam(name, camera_index=args.camera)
    else:
        path = copy_from_file(name, source)

    if path is None:
        log.warning("Enrolment aborted — no image saved.")
        sys.exit(1)

    ok = verify_encoding(path)
    if not ok:
        log.warning("Image saved at %s but face verification failed.", path)
        log.warning("Consider replacing it with a clearer photo.")
    else:
        log.info("Enrolment complete for '%s'.", name)
        log.info("Restart server.py or call  GET /reload-faces  to activate.")


if __name__ == "__main__":
    main()
