"""
face_engine.py — Face loading and recognition logic (DeepFace backend).

Drop-in replacement for the face_recognition-based version.
No dlib / CMake required — install with:
    pip install deepface opencv-python tf-keras

Folder convention for known_faces/:
  ┌─ known_faces/
  │   ├─ John Doe.jpg          (single image  → name = "John Doe")
  │   ├─ Jane Smith.png
  │   └─ John Doe/             (multi-image folder → name = "John Doe")
  │       ├─ 1.jpg
  │       └─ 2.jpg
"""

from __future__ import annotations

import logging
import os
import time
from dataclasses import dataclass
from pathlib import Path
from typing import List, Tuple

import cv2
import numpy as np

from config import CFG

log = logging.getLogger(__name__)

_IMG_EXTS = {".jpg", ".jpeg", ".png", ".bmp", ".webp"}

# DeepFace model to use — "Facenet" is fast and accurate; alternatives:
# "VGG-Face", "ArcFace", "Facenet512", "DeepFace", "SFace"
_MODEL_NAME   = "Facenet"
_DETECTOR     = "opencv"   # fast CPU detector; alternatives: "ssd", "mtcnn"
_DISTANCE_METRIC = "cosine"   # "cosine" | "euclidean" | "euclidean_l2"


# ─────────────────────────────────────────────
#  Data types
# ─────────────────────────────────────────────

@dataclass
class KnownFace:
    name: str
    embedding: np.ndarray   # 1-D float array from DeepFace


@dataclass
class RecognitionResult:
    name: str
    confidence: float                         # 0–100 %
    location: Tuple[int, int, int, int]       # top, right, bottom, left


# ─────────────────────────────────────────────
#  Known-face loader
# ─────────────────────────────────────────────

def load_known_faces(directory: str = CFG.KNOWN_FACES_DIR) -> List[KnownFace]:
    """Walk *directory* and return KnownFace objects with DeepFace embeddings."""
    # Import here so the module loads even before deepface is installed
    from deepface import DeepFace  # noqa: PLC0415

    base = Path(directory)
    if not base.is_dir():
        log.error("Known-faces directory not found: %s", base.resolve())
        return []

    known: List[KnownFace] = []

    # ── files directly in the folder ──────────
    for img_path in sorted(base.iterdir()):
        if img_path.is_file() and img_path.suffix.lower() in _IMG_EXTS:
            name = img_path.stem.replace("_", " ").strip()
            _embed_and_append(img_path, name, known, DeepFace)

    # ── sub-folders (one person per folder) ───
    for sub in sorted(base.iterdir()):
        if sub.is_dir():
            name = sub.name.replace("_", " ").strip()
            for img_path in sorted(sub.iterdir()):
                if img_path.is_file() and img_path.suffix.lower() in _IMG_EXTS:
                    _embed_and_append(img_path, name, known, DeepFace)

    log.info(
        "Loaded %d embedding(s) for %d unique name(s).",
        len(known), len({k.name for k in known}),
    )
    return known


def _embed_and_append(path: Path, name: str, target: List[KnownFace], DeepFace) -> None:
    try:
        result = DeepFace.represent(
            img_path    = str(path),
            model_name  = _MODEL_NAME,
            detector_backend = _DETECTOR,
            enforce_detection = False,   # don't crash if face not found
        )
        if not result:
            log.warning("No face detected in %s — skipping.", path)
            return
        for face in result:
            emb = np.array(face["embedding"], dtype=np.float32)
            target.append(KnownFace(name=name, embedding=emb))
        log.debug("Embedded %d face(s) from %s → '%s'", len(result), path.name, name)
    except Exception as exc:
        log.warning("Failed to embed %s: %s", path, exc)


# ─────────────────────────────────────────────
#  Recognition engine
# ─────────────────────────────────────────────

class FaceEngine:
    """
    Wraps a loaded set of known-face embeddings and provides per-frame
    recognition using DeepFace.  Thread-safe for reading.
    """

    def __init__(self) -> None:
        self._known: List[KnownFace] = []
        self.reload()

    def reload(self) -> None:
        """Re-scan the known_faces directory (hot-reload without restart)."""
        self._known = load_known_faces()

    @property
    def ready(self) -> bool:
        return len(self._known) > 0

    def recognise_frame(self, bgr_frame: np.ndarray) -> List[RecognitionResult]:
        """
        Detect and recognise all faces in one BGR OpenCV frame.
        Returns a (possibly empty) list of RecognitionResult.
        """
        from deepface import DeepFace  # noqa: PLC0415

        # ── Downscale for speed ────────────────
        scale = CFG.FRAME_SCALE
        small = cv2.resize(bgr_frame, (0, 0), fx=scale, fy=scale)
        rgb   = cv2.cvtColor(small, cv2.COLOR_BGR2RGB)

        # Detect all faces and get their embeddings + bounding boxes
        try:
            detections = DeepFace.represent(
                img_path         = rgb,
                model_name       = _MODEL_NAME,
                detector_backend = _DETECTOR,
                enforce_detection = False,
            )
        except Exception as exc:
            log.debug("represent() error: %s", exc)
            return []

        if not detections:
            return []

        results: List[RecognitionResult] = []
        inv = 1.0 / scale

        for det in detections:
            emb = np.array(det["embedding"], dtype=np.float32)
            name, conf = self._best_match(emb)

            # Bounding box from DeepFace (may be absent if enforce_detection=False)
            region = det.get("facial_area") or {}
            x  = int(region.get("x", 0) * inv)
            y  = int(region.get("y", 0) * inv)
            w  = int(region.get("w", 80) * inv)
            h  = int(region.get("h", 80) * inv)
            # Convert to (top, right, bottom, left) to match original API
            loc = (y, x + w, y + h, x)
            results.append(RecognitionResult(name=name, confidence=conf, location=loc))

        return results

    # ── private ───────────────────────────────

    def _best_match(self, embedding: np.ndarray) -> Tuple[str, float]:
        """
        Return (name, confidence%) using cosine similarity against all
        stored embeddings.  Falls back to ("Unknown", 0.0) if no match.
        """
        if not self._known:
            return "Unknown", 0.0

        emb_norm = embedding / (np.linalg.norm(embedding) + 1e-10)

        best_name  = "Unknown"
        best_score = -1.0

        for kf in self._known:
            kf_norm = kf.embedding / (np.linalg.norm(kf.embedding) + 1e-10)
            cosine_sim = float(np.dot(emb_norm, kf_norm))   # −1 … +1
            if cosine_sim > best_score:
                best_score = cosine_sim
                best_name  = kf.name

        # Map cosine similarity (−1…+1) to confidence (0…100)
        confidence = round(max(0.0, best_score) * 100, 1)

        if confidence < CFG.CONFIDENCE_THRESHOLD:
            return "Unknown", confidence

        return best_name, confidence


# ─────────────────────────────────────────────
#  OpenCV overlay helpers  (unchanged from original)
# ─────────────────────────────────────────────

_GREEN  = (0, 220, 60)
_RED    = (0, 60, 220)
_YELLOW = (0, 200, 220)
_WHITE  = (255, 255, 255)
_BLACK  = (0, 0, 0)


def draw_results(frame: np.ndarray, results: List[RecognitionResult]) -> np.ndarray:
    for r in results:
        top, right, bottom, left = r.location
        known  = r.name != "Unknown"
        colour = _GREEN if known else _RED
        label  = f"{r.name}  {r.confidence:.1f}%" if known else f"Unknown  {r.confidence:.1f}%"

        cv2.rectangle(frame, (left, top), (right, bottom), colour, 2)

        (tw, th), _ = cv2.getTextSize(label, cv2.FONT_HERSHEY_SIMPLEX, 0.65, 1)
        cv2.rectangle(frame, (left, bottom - th - 10), (left + tw + 8, bottom), colour, cv2.FILLED)
        cv2.putText(frame, label, (left + 4, bottom - 5),
                    cv2.FONT_HERSHEY_SIMPLEX, 0.65, _BLACK, 1, cv2.LINE_AA)
    return frame


def draw_status_bar(frame: np.ndarray, text: str, colour=_YELLOW) -> np.ndarray:
    cv2.rectangle(frame, (0, 0), (frame.shape[1], 36), _BLACK, cv2.FILLED)
    cv2.putText(frame, text, (8, 26),
                cv2.FONT_HERSHEY_SIMPLEX, 0.72, colour, 2, cv2.LINE_AA)
    return frame


def draw_success_overlay(frame: np.ndarray, name: str, confidence: float) -> np.ndarray:
    overlay = frame.copy()
    cv2.rectangle(overlay, (0, 0), (frame.shape[1], frame.shape[0]), _GREEN, cv2.FILLED)
    cv2.addWeighted(overlay, 0.25, frame, 0.75, 0, frame)
    lines = [
        ("Attendance Logged!", 0.95, _WHITE, 2),
        (name,                0.80, _GREEN, 2),
        (f"Confidence: {confidence:.1f}%", 0.65, _WHITE, 1),
    ]
    h = frame.shape[0]
    for i, (text, scale, colour, thickness) in enumerate(lines):
        (tw, th), _ = cv2.getTextSize(text, cv2.FONT_HERSHEY_SIMPLEX, scale, thickness)
        x = (frame.shape[1] - tw) // 2
        y = h // 3 + i * int(th * 3.0)
        cv2.putText(frame, text, (x, y),
                    cv2.FONT_HERSHEY_SIMPLEX, scale, colour, thickness, cv2.LINE_AA)
    return frame
