import base64
import os
import re
import time
from datetime import datetime

import cv2
import numpy as np

from database import get_db

MODEL_DIR = "models"
YUNET_PATH = os.path.join(MODEL_DIR, "face_detection_yunet_2023mar.onnx")
SFACE_PATH = os.path.join(MODEL_DIR, "face_recognition_sface_2021dec.onnx")

os.makedirs("enrolled_faces", exist_ok=True)
os.makedirs("captured_proofs", exist_ok=True)
os.makedirs("attendance_logs", exist_ok=True)

detector = cv2.FaceDetectorYN.create(YUNET_PATH, "", (320, 320), 0.72, 0.3, 5000)
recognizer = cv2.FaceRecognizerSF.create(SFACE_PATH, "")

COSINE_THRESHOLD = 0.42
_presence_streak = {"student_id": None, "count": 0, "last_seen": 0.0}


def sanitize_slug(text, fallback="Unknown"):
    clean = "_".join(str(text).strip().split())
    clean = re.sub(r"[^A-Za-z0-9_-]", "", clean)
    return clean or fallback


def decode_image_input(image_data):
    """Decodes data-URL/base64 string or raw JPEG/PNG bytes into a BGR OpenCV image."""
    if not image_data:
        return None
    if isinstance(image_data, (bytes, bytearray)):
        if len(image_data) == 0:
            return None
        arr = np.frombuffer(image_data, dtype=np.uint8)
        return cv2.imdecode(arr, cv2.IMREAD_COLOR)
    if isinstance(image_data, str):
        raw_b64 = image_data.split(",", 1)[1] if "," in image_data else image_data
        raw_bytes = base64.b64decode(raw_b64)
        arr = np.frombuffer(raw_bytes, dtype=np.uint8)
        return cv2.imdecode(arr, cv2.IMREAD_COLOR)
    return None


def compute_face_alignment_guidance(face_box, frame_shape):
    """Returns concise, pure-ASCII <=16-char framing guidance for both web UI and 16x2 LCD."""
    if face_box is None or frame_shape is None or len(frame_shape) < 2:
        return "Hold Still..."

    frame_h, frame_w = frame_shape[0], frame_shape[1]
    if frame_w <= 0 or frame_h <= 0:
        return "Hold Still..."

    x, y, w, h = [float(v) for v in face_box[:4]]
    cx = x + (w * 0.5)
    cy = y + (h * 0.5)

    dx_ratio = (cx - (frame_w * 0.5)) / frame_w
    dy_ratio = (cy - (frame_h * 0.48)) / frame_h
    area_ratio = (w * h) / (frame_w * frame_h)

    if abs(dx_ratio) > 0.14:
        return "Move Right" if dx_ratio < 0 else "Move Left"
    if abs(dy_ratio) > 0.14:
        return "Tilt Chin Up" if dy_ratio < 0 else "Tilt Chin Down"
    if area_ratio < 0.045:
        return "Move Closer"
    if area_ratio > 0.36:
        return "Move Back"
    return "Hold Still..."


def detect_faces(frame, source="webcam"):
    h, w, _ = frame.shape
    min_score = 0.65 if source == "esp32" else 0.72
    detector.setScoreThreshold(min_score)
    detector.setInputSize((w, h))
    _, faces = detector.detect(frame)
    if faces is not None and len(faces) > 0:
        return faces

    if source == "esp32":
        lab = cv2.cvtColor(frame, cv2.COLOR_BGR2LAB)
        l_chan, a_chan, b_chan = cv2.split(lab)
        clahe = cv2.createCLAHE(clipLimit=2.2, tileGridSize=(8, 8))
        enhanced = cv2.cvtColor(cv2.merge([clahe.apply(l_chan), a_chan, b_chan]), cv2.COLOR_LAB2BGR)
        detector.setInputSize((w, h))
        _, faces = detector.detect(enhanced)
        if faces is not None and len(faces) > 0:
            return faces

    return []


def is_live_face(frame, face_box, source="webcam"):
    """Rejects flat screen/paper spoofs while allowing natural lighting on OV2640."""
    x, y, w, h = [int(v) for v in face_box[:4]]
    fh, fw, _ = frame.shape
    x1, y1 = max(0, x), max(0, y)
    x2, y2 = min(fw, x + w), min(fh, y + h)
    roi = frame[y1:y2, x1:x2]
    if roi.size == 0 or roi.shape[0] < 36 or roi.shape[1] < 36:
        return False

    gray = cv2.cvtColor(roi, cv2.COLOR_BGR2GRAY)
    laplacian_var = cv2.Laplacian(gray, cv2.CV_64F).var()
    hsv = cv2.cvtColor(roi, cv2.COLOR_BGR2HSV)
    sat_std = float(np.std(hsv[:, :, 1]))

    min_lap = 12.0 if source == "esp32" else 22.0
    min_sat = 6.5 if source == "esp32" else 9.0
    return laplacian_var >= min_lap and sat_std >= min_sat


def extract_embedding(frame, face_box):
    aligned = recognizer.alignCrop(frame, face_box)
    if aligned is None or aligned.size == 0:
        return None
    return recognizer.feature(aligned)


def match_enrolled_student(live_feature):
    conn = get_db()
    students = conn.execute("SELECT * FROM students").fetchall()
    conn.close()

    best_student = None
    best_score = -1.0

    for stu in students:
        emb_path = os.path.join("enrolled_faces", stu["embedding_file"])
        if not os.path.exists(emb_path):
            continue
        stored_feat = np.load(emb_path)
        score = recognizer.match(live_feature, stored_feat, cv2.FaceRecognizerSF_FR_COSINE)
        if score > best_score:
            best_score = score
            best_student = dict(stu)

    if best_student and best_score >= COSINE_THRESHOLD:
        return best_student, best_score
    return None, best_score


def extract_face_feature(image_data, exclude_student_id=None, source="webcam"):
    """Extracts 128-D embedding for enrollment/update and prevents duplicate face registration."""
    frame = decode_image_input(image_data)
    if frame is None:
        return None, "Invalid image data."

    faces = detect_faces(frame, source=source)
    if len(faces) == 0:
        return None, "No face detected. Ensure good lighting and look directly at the camera."

    face = max(faces, key=lambda f: float(f[2]) * float(f[3]))
    feat = extract_embedding(frame, face)
    if feat is None:
        return None, "Unable to align facial features. Try another photo."

    conn = get_db()
    students = conn.execute("SELECT student_id, full_name, embedding_file FROM students").fetchall()
    conn.close()

    for stu in students:
        if exclude_student_id and stu["student_id"] == exclude_student_id:
            continue
        emb_path = os.path.join("enrolled_faces", stu["embedding_file"])
        if not os.path.exists(emb_path):
            continue
        stored_feat = np.load(emb_path)
        score = recognizer.match(feat, stored_feat, cv2.FaceRecognizerSF_FR_COSINE)
        if score >= 0.52:
            return None, f"Face already registered to {stu['full_name']} ({stu['student_id']})."

    return feat, None


def verify_instant_presence(image_data, source="webcam"):
    """Instant face recognition & liveness flow for live camera frames."""
    frame = decode_image_input(image_data)
    if frame is None:
        return {"status": "ERROR", "message": "Invalid image frame"}, None, None

    faces = detect_faces(frame, source=source)
    if len(faces) == 0:
        return {
            "status": "NO_FACE",
            "alignment_hint": "",
            "message": "Center Face in Frame",
        }, None, frame

    primary_face = max(faces, key=lambda f: float(f[2]) * float(f[3]))
    alignment_hint = compute_face_alignment_guidance(primary_face, frame.shape)

    live_faces = [f for f in faces if is_live_face(frame, f, source=source)]
    if len(live_faces) == 0:
        return {
            "status": "SPOOF",
            "alignment_hint": alignment_hint,
            "message": f"Spoof blocked - {alignment_hint}",
        }, None, frame

    face = max(live_faces, key=lambda f: float(f[2]) * float(f[3]))
    alignment_hint = compute_face_alignment_guidance(face, frame.shape)
    feat = extract_embedding(frame, face)
    if feat is None:
        return {
            "status": "NO_FACE",
            "alignment_hint": alignment_hint,
            "message": alignment_hint,
        }, None, frame

    student, sim = match_enrolled_student(feat)
    if student is None:
        return {
            "status": "UNKNOWN",
            "alignment_hint": alignment_hint,
            "message": f"Unregistered face ({sim:.2f}) - {alignment_hint}",
        }, None, frame

    # Require 2 consecutive matching frames within 2.5s to prevent transient misreads
    now = time.time()
    sid = student["student_id"]
    if (
        _presence_streak["student_id"] == sid
        and (now - _presence_streak["last_seen"]) <= 2.5
    ):
        _presence_streak["count"] += 1
    else:
        _presence_streak["count"] = 1
    _presence_streak["student_id"] = sid
    _presence_streak["last_seen"] = now

    if _presence_streak["count"] < 2:
        return {
            "status": "NO_FACE",
            "alignment_hint": alignment_hint,
            "message": f"{student['full_name']} - {alignment_hint}",
        }, None, frame

    _presence_streak["count"] = 0
    _presence_streak["student_id"] = None
    return None, student, frame


def identify_offline_face(raw_bytes):
    """Matches an offline buffered JPEG capture from ESP32-CAM against enrolled students."""
    frame = decode_image_input(raw_bytes)
    if frame is None:
        return None, None

    faces = detect_faces(frame, source="esp32")
    if len(faces) == 0:
        return None, frame

    face = max(faces, key=lambda f: float(f[2]) * float(f[3]))
    if not is_live_face(frame, face, source="esp32"):
        return None, frame

    feat = extract_embedding(frame, face)
    if feat is None:
        return None, frame

    student, _ = match_enrolled_student(feat)
    return student, frame


def save_proof_snapshot(frame, student_id, full_name, subject_code, status="PRESENT", capture_dt=None):
    """
    Saves captured attendance proof in structured subfolders:
    captured_proofs/<Date>/<SubjectCode>/<Date>_<Time12h>_<StudentID>_<FullName>_<Status>.jpg
    Returns (relative_proof_path, sd_card_target_path).
    """
    if frame is None:
        return "", ""

    now = capture_dt or datetime.now()
    date_folder = now.strftime("%Y-%m-%d")
    subj_folder = sanitize_slug(subject_code, "General")
    time_12h = now.strftime("%I-%M-%S%p")

    safe_id = sanitize_slug(student_id)
    safe_name = sanitize_slug(full_name)
    safe_status = sanitize_slug(status, "PRESENT").upper()

    filename = f"{date_folder}_{time_12h}_{safe_id}_{safe_name}_{safe_status}.jpg"
    local_dir = os.path.join("captured_proofs", date_folder, subj_folder)
    os.makedirs(local_dir, exist_ok=True)

    abs_local_path = os.path.join(local_dir, filename)
    cv2.imwrite(abs_local_path, frame, [int(cv2.IMWRITE_JPEG_QUALITY), 88])

    rel_path = f"{date_folder}/{subj_folder}/{filename}"
    sd_target_path = f"/captured_proofs/{date_folder}/{subj_folder}/{filename}"
    return rel_path, sd_target_path


def save_reference_portrait(image_data, student_id, full_name):
    """Saves a clean reference portrait in enrolled_faces/ for 1:1 MicroSD synchronization."""
    frame = decode_image_input(image_data)
    if frame is None:
        return ""
    safe_id = sanitize_slug(student_id)
    safe_name = sanitize_slug(full_name)
    filename = f"{safe_id}_{safe_name}.jpg"
    abs_path = os.path.join("enrolled_faces", filename)
    cv2.imwrite(abs_path, frame, [int(cv2.IMWRITE_JPEG_QUALITY), 88])
    return filename


def reset_scanner_cache():
    """Clears transient consecutive-frame verification streaks when scanner stops or switches source."""
    _presence_streak["student_id"] = None
    _presence_streak["count"] = 0
    _presence_streak["last_seen"] = 0.0