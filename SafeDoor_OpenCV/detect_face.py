"""YuNet face detection: use --image PATH for a photo, or no arguments for webcam."""

from pathlib import Path
import argparse
import time

import cv2
import numpy as np


BASE_DIR = Path(__file__).resolve().parent
MODEL_PATH = BASE_DIR / "models" / "face_detection_yunet_2023mar.onnx"


def detect_and_draw(detector, frame):
    height, width = frame.shape[:2]
    # Keep large photos within a useful detection scale; draw in original coordinates.
    scale = min(1.0, 640.0 / max(width, height))
    detect_width = max(1, round(width * scale))
    detect_height = max(1, round(height * scale))
    detection_frame = cv2.resize(frame, (detect_width, detect_height)) if scale < 1 else frame
    detector.setInputSize((detect_width, detect_height))
    started = time.perf_counter()
    _, faces = detector.detect(detection_frame)
    elapsed_ms = (time.perf_counter() - started) * 1000
    if faces is not None:
        faces = faces.copy()
        faces[:, [0, 2, 4, 6, 8, 10, 12]] *= width / detect_width
        faces[:, [1, 3, 5, 7, 9, 11, 13]] *= height / detect_height
    output = frame.copy()
    count = 0 if faces is None else len(faces)
    if faces is not None:
        for face in faces:
            x, y, w, h = np.round(face[:4]).astype(int)
            cv2.rectangle(output, (x, y), (x + w, y + h), (0, 255, 0), 2)
            for px, py in face[4:14].reshape(5, 2):
                cv2.circle(output, (int(px), int(py)), 3, (0, 0, 255), -1)
    cv2.putText(output, f"Faces: {count} | Detect: {elapsed_ms:.1f} ms",
                (10, 30), cv2.FONT_HERSHEY_SIMPLEX, 0.65, (0, 255, 0), 2)
    return output, count


def main():
    parser = argparse.ArgumentParser(description="SafeDoor YuNet face detection")
    parser.add_argument("--image", help="Photo path; omit to use webcam")
    parser.add_argument("--camera", type=int, default=0, help="Camera index (default: 0)")
    args = parser.parse_args()

    if not MODEL_PATH.is_file():
        raise FileNotFoundError(f"Model missing: {MODEL_PATH}. Run setup.ps1 first.")
    detector = cv2.FaceDetectorYN.create(
        str(MODEL_PATH), "", (320, 320),
        score_threshold=0.8, nms_threshold=0.3, top_k=5000,
    )
    if args.image:
        image_path = Path(args.image)
        if not image_path.is_absolute():
            image_path = BASE_DIR / image_path
        if not image_path.is_file():
            raise FileNotFoundError(f"Photo missing: {image_path}")
        frame = cv2.imdecode(np.fromfile(str(image_path), dtype=np.uint8), cv2.IMREAD_COLOR)
        if frame is None:
            raise RuntimeError(f"Cannot decode photo: {image_path}")
        output, count = detect_and_draw(detector, frame)
        print(f"Detected faces: {count}")
        try:
            cv2.imshow("SafeDoor - Photo (press any key to close)", output)
            cv2.waitKey(0)
        finally:
            cv2.destroyAllWindows()
        return

    cap = cv2.VideoCapture(args.camera)
    try:
        if not cap.isOpened():
            raise RuntimeError("Cannot open camera. Check permissions or try --camera 1.")
        cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
        cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
        print("Webcam running. Press Q or Escape in the video window to quit.")
        while True:
            ok, frame = cap.read()
            if not ok:
                raise RuntimeError("Cannot read camera frame.")
            output, _ = detect_and_draw(detector, frame)
            cv2.imshow("SafeDoor - Webcam", output)
            if cv2.waitKey(1) & 0xFF in (ord("q"), ord("Q"), 27):
                break
    finally:
        cap.release()
        cv2.destroyAllWindows()


if __name__ == "__main__":
    main()
