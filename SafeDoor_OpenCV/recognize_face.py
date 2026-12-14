"""Compare webcam/photo faces with local SFace registrations."""
from pathlib import Path
import argparse

import cv2
import numpy as np

BASE_DIR = Path(__file__).resolve().parent


class FaceRecognition:
    def __init__(self, threshold=0.5):
        self.threshold = threshold
        self.detector = cv2.FaceDetectorYN.create(
            str(BASE_DIR / 'models/face_detection_yunet_2023mar.onnx'), '',
            (320, 320), score_threshold=0.8, nms_threshold=0.3, top_k=5000)
        self.recognizer = cv2.FaceRecognizerSF.create(
            str(BASE_DIR / 'models/face_recognition_sface_2021dec.onnx'), '')
        self.database = []
        for path in sorted((BASE_DIR / 'face_db').glob('*.npy')):
            features = np.load(path, allow_pickle=False)
            if (features.ndim != 2 or features.shape[1] != 128
                    or len(features) == 0 or not np.isfinite(features).all()
                    or np.any(np.linalg.norm(features, axis=1) == 0)):
                raise ValueError(f'Invalid registration: {path}')
            self.database.append((path.stem, features.astype(np.float32)))
        if not self.database:
            raise ValueError('No registrations. Run register_faces.py first.')

    def recognize_faces(self, frame):
        """Return one result per face; [] means no face was detected.

        bbox is [x, y, width, height] in original frame coordinates.
        Similarity is a cosine score, not a probability.
        """
        height, width = frame.shape[:2]
        scale = min(1.0, 640 / max(width, height))
        dw, dh = max(1, round(width * scale)), max(1, round(height * scale))
        small = cv2.resize(frame, (dw, dh)) if scale < 1 else frame
        self.detector.setInputSize((dw, dh))
        _, faces = self.detector.detect(small)
        if faces is None:
            return []
        results = []
        for detected in faces:
            face = detected.copy()
            face[[0, 2, 4, 6, 8, 10, 12]] *= width / dw
            face[[1, 3, 5, 7, 9, 11, 13]] *= height / dh
            bbox = np.round(face[:4]).astype(int).tolist()
            if min(detected[2:4]) < 40:
                results.append(dict(status='low_quality', name=None, similarity=None, bbox=bbox))
                continue
            aligned = self.recognizer.alignCrop(frame, face)
            feature = self.recognizer.feature(aligned)
            name, best = None, -float('inf')
            for candidate, references in self.database:
                for reference in references:
                    score = float(self.recognizer.match(
                        feature, reference.reshape(1, 128), cv2.FaceRecognizerSF_FR_COSINE))
                    if score > best:
                        name, best = candidate, score
            registered = best >= self.threshold
            results.append(dict(status='registered' if registered else 'unknown',
                                name=name if registered else None, similarity=best, bbox=bbox))
        return results


def draw_results(frame, results):
    output = frame.copy()
    if not results:
        cv2.putText(output, 'No face', (10, 30), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 255, 255), 2)
    for result in results:
        x, y, w, h = result['bbox']
        color = (0, 255, 0) if result['status'] == 'registered' else (0, 165, 255)
        if result['status'] == 'low_quality':
            label = 'Face too small'
        else:
            label = f"{result['name'] or 'Unknown'} {result['similarity']:.3f}"
        cv2.rectangle(output, (x, y), (x + w, y + h), color, 2)
        cv2.putText(output, label, (max(0, x), max(25, y - 10)),
                    cv2.FONT_HERSHEY_SIMPLEX, 0.65, color, 2)
    return output


def main():
    parser = argparse.ArgumentParser(description='SafeDoor registered face recognition')
    parser.add_argument('--camera', type=int, default=0)
    parser.add_argument('--threshold', type=float, default=0.5)
    parser.add_argument('--image', help='Use a photo instead of webcam')
    parser.add_argument('--no-display', action='store_true', help='Photo mode: print results without a window')
    args = parser.parse_args()
    if not -1 <= args.threshold <= 1:
        parser.error('Threshold must be between -1 and 1.')
    if args.no_display and not args.image:
        parser.error('--no-display requires --image.')
    engine = FaceRecognition(args.threshold)
    print('Registered names:', ', '.join(name for name, _ in engine.database))
    if args.image:
        path = Path(args.image)
        if not path.is_absolute():
            path = BASE_DIR / path
        image = cv2.imdecode(np.fromfile(str(path), dtype=np.uint8), cv2.IMREAD_COLOR)
        if image is None:
            raise ValueError(f'Cannot decode photo: {path}')
        results = engine.recognize_faces(image)
        print(results if results else 'No face')
        if not args.no_display:
            try:
                cv2.imshow('SafeDoor - Recognition', draw_results(image, results))
                cv2.waitKey(0)
            finally:
                cv2.destroyAllWindows()
        return
    cap = cv2.VideoCapture(args.camera)
    try:
        if not cap.isOpened():
            raise RuntimeError('Cannot open camera. Check permissions or try --camera 1.')
        cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
        cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
        print('Press Q or Esc in the video window to quit.')
        while True:
            ok, frame = cap.read()
            if not ok:
                raise RuntimeError('Cannot read camera frame.')
            cv2.imshow('SafeDoor - Recognition', draw_results(frame, engine.recognize_faces(frame)))
            if cv2.waitKey(1) & 0xFF in (ord('q'), ord('Q'), 27):
                break
    finally:
        cap.release()
        cv2.destroyAllWindows()


if __name__ == '__main__':
    main()
