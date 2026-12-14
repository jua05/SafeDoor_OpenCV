"""Register local face photos as SFace features; original photos are preserved."""
from pathlib import Path
import argparse
import os
import re
import tempfile

import cv2
import numpy as np

BASE_DIR = Path(__file__).resolve().parent


def extract_feature(detector, recognizer, image):
    height, width = image.shape[:2]
    scale = min(1.0, 640 / max(width, height))
    dw, dh = max(1, round(width * scale)), max(1, round(height * scale))
    small = cv2.resize(image, (dw, dh)) if scale < 1 else image
    detector.setInputSize((dw, dh))
    _, faces = detector.detect(small)
    count = 0 if faces is None else len(faces)
    if count != 1:
        raise ValueError(f"Expected exactly one face, found {count}")
    face = faces[0].copy()
    face[[0, 2, 4, 6, 8, 10, 12]] *= width / dw
    face[[1, 3, 5, 7, 9, 11, 13]] *= height / dh
    aligned = recognizer.alignCrop(image, face)
    feature = recognizer.feature(aligned).reshape(-1).astype(np.float32)
    if feature.size != 128 or not np.isfinite(feature).all():
        raise ValueError("Invalid SFace feature")
    norm = np.linalg.norm(feature)
    if norm <= 0:
        raise ValueError("Empty SFace feature")
    return feature / norm


def main():
    parser = argparse.ArgumentParser(description="Register photos from registration_photos/NAME")
    parser.add_argument("--name", required=True, help="Person folder, e.g. jua")
    parser.add_argument("--overwrite", action="store_true", help="Explicitly replace an existing registration")
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9_-]+", args.name):
        parser.error("Use only English letters, digits, _ and - for the name.")
    source = BASE_DIR / "registration_photos" / args.name
    destination = BASE_DIR / "face_db" / f"{args.name}.npy"
    if destination.exists() and not args.overwrite:
        parser.error("Registration exists. Use --overwrite only if you intend to replace it.")
    if not source.is_dir():
        parser.error(f"Photo folder missing: {source}")
    photos = sorted(p for p in source.iterdir()
                    if p.is_file() and p.suffix.lower() in {".jpg", ".jpeg", ".png", ".bmp", ".webp"})
    if not photos:
        parser.error(f"No photos yet. Put at least 5 photos in: {source}")
    for name in ("face_detection_yunet_2023mar.onnx", "face_recognition_sface_2021dec.onnx"):
        if not (BASE_DIR / "models" / name).is_file():
            parser.error(f"Model missing: models/{name}")
    detector = cv2.FaceDetectorYN.create(
        str(BASE_DIR / "models/face_detection_yunet_2023mar.onnx"), "", (320, 320),
        score_threshold=0.8, nms_threshold=0.3, top_k=5000)
    recognizer = cv2.FaceRecognizerSF.create(
        str(BASE_DIR / "models/face_recognition_sface_2021dec.onnx"), "")
    features = []
    for photo in photos:
        try:
            image = cv2.imdecode(np.fromfile(str(photo), dtype=np.uint8), cv2.IMREAD_COLOR)
            if image is None:
                raise ValueError("Cannot decode photo")
            features.append(extract_feature(detector, recognizer, image))
            print(f"OK: {photo.name}")
        except (ValueError, OSError, cv2.error) as error:
            print(f"SKIP: {photo.name}: {error}")
    if len(features) < 5:
        parser.error(f"Only {len(features)} usable photos. Need at least 5. No registration written.")
    data = np.stack(features)
    destination.parent.mkdir(parents=True, exist_ok=True)
    # Save and validate before replacing the final registration.
    fd, temporary = tempfile.mkstemp(suffix=".npy", dir=destination.parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            np.save(stream, data, allow_pickle=False)
        restored = np.load(temporary, allow_pickle=False)
        if not np.array_equal(data, restored):
            raise RuntimeError("Registration verification failed")
        os.replace(temporary, destination)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)
    print(f"Saved: {destination} | shape={data.shape}")
    print("Original photos preserved. Features are personal data; keep them private.")


if __name__ == "__main__":
    main()
