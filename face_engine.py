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

detector = cv2.FaceDetectorYN.create(YUNET_PATH, "", (320, 320), 0.75, 0.3, 5000)
recognizer = cv2.FaceRecognizerSF.create(SFACE_PATH, "")

COSINE_THRESHOLD_WEBCAM = 0.43
COSINE_THRESHOLD_ESP32 = 0.40
SECOND_BEST_MARGIN = 0.045

_presence_streak = {"student_id": None, "count": 0, "last_seen": 0.0}
_unknown_streak = {"count": 0, "last_seen": 0.0}


def sanitize_slug(text, fallback="Unknown"):
    clean = "_".join(str(text).strip().split())
    clean = re.sub(r"[^A-Za-z0-9_-]", "", clean)
    return clean or fallback


def decode_image_input(image_input):
    """Decodes either a base64 data-URI string or raw JPEG bytes into an OpenCV BGR frame."""
    if image_input is None:
        return None
    if isinstance(image_input, (bytes, bytearray)):
        if len(image_input) == 0:
            return None
        arr = np.frombuffer(image_input, np.uint8)
        return cv2.imdecode(arr, cv2.IMREAD_COLOR)
    if isinstance(image_input, str):
        b64_part = image_input.split(",", 1)[1] if "," in image_input else image_input
        if not b64_part.strip():
            return None
        try:
            raw = base64.b64decode(b64_part)
            arr = np.frombuffer(raw, np.uint8)
            return cv2.imdecode(arr, cv2.IMREAD_COLOR)
        except Exception:
            return None
    return None


def normalize_frame_lighting(frame, source="webcam"):
    """Applies gentle CLAHE luminance equalization on OV2640/ESP32 frames for consistent embeddings."""
    if frame is None or frame.size == 0 or source != "esp32":
        return frame
    lab = cv2.cvtColor(frame, cv2.COLOR_BGR2LAB)
    l_chan, a_chan, b_chan = cv2.split(lab)
    clahe = cv2.createCLAHE(clipLimit=2.0, tileGridSize=(8, 8))
    return cv2.cvtColor(cv2.merge([clahe.apply(l_chan), a_chan, b_chan]), cv2.COLOR_LAB2BGR)


def is_face_well_framed(face_box, frame_shape):
    """
    Rejects partial heads, hairline/chin crops, extreme profiles, and edge-clipped faces
    before running biometric recognition so they trigger framing guidance instead of false alerts.
    """
    if face_box is None or frame_shape is None or len(frame_shape) < 2:
        return False

    frame_h, frame_w = frame_shape[0], frame_shape[1]
    if frame_w <= 0 or frame_h <= 0:
        return False

    x, y, w, h = [float(v) for v in face_box[:4]]
    if w < 52 or h < 56:
        return False

    # Reject faces clipped at the edges of the viewport
    margin_x = frame_w * 0.05
    margin_y = frame_h * 0.05
    if x < margin_x or y < margin_y or (x + w) > (frame_w - margin_x) or (y + h) > (frame_h - margin_y):
        return False

    # Require reasonable aspect ratio and area
    aspect = w / max(h, 1.0)
    if aspect < 0.58 or aspect > 1.35:
        return False

    area_ratio = (w * h) / (frame_w * frame_h)
    if area_ratio < 0.045 or area_ratio > 0.42:
        return False

    # Center offset check
    cx = x + (w * 0.5)
    cy = y + (h * 0.5)
    dx_ratio = abs((cx - (frame_w * 0.5)) / frame_w)
    dy_ratio = abs((cy - (frame_h * 0.48)) / frame_h)
    if dx_ratio > 0.18 or dy_ratio > 0.18:
        return False

    # Verify YuNet 5-point landmarks (eyes + nose inside face box and properly ordered)
    if len(face_box) >= 14:
        re_x, re_y = float(face_box[4]), float(face_box[5])
        le_x, le_y = float(face_box[6]), float(face_box[7])
        nose_x, nose_y = float(face_box[8]), float(face_box[9])
        if not (x <= re_x < nose_x < le_x <= x + w):
            return False
        if not (y <= re_y <= y + h and y <= le_y <= y + h and y <= nose_y <= y + h):
            return False

    return True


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
    if area_ratio < 0.048:
        return "Move Closer"
    if area_ratio > 0.36:
        return "Move Back"
    return "Hold Still..."


def detect_faces(frame, source="webcam"):
    h, w, _ = frame.shape
    min_score = 0.74 if source == "esp32" else 0.78
    detector.setScoreThreshold(min_score)
    detector.setInputSize((w, h))
    _, faces = detector.detect(frame)
    if faces is not None and len(faces) > 0:
        return faces

    if source == "esp32":
        enhanced = normalize_frame_lighting(frame, source="esp32")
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
    sharpness = cv2.Laplacian(gray, cv2.CV_64F).var()
    hsv = cv2.cvtColor(roi, cv2.COLOR_BGR2HSV)
    sat_std = float(np.std(hsv[:, :, 1]))

    min_sharp = 14.0 if source == "esp32" else 20.0
    min_sat = 7.0 if source == "esp32" else 9.0
    return sharpness >= min_sharp and sat_std >= min_sat


def extract_embedding(frame, face_box, source="webcam"):
    proc_frame = normalize_frame_lighting(frame, source=source)
    aligned = recognizer.alignCrop(proc_frame, face_box)
    if aligned is None or aligned.size == 0:
        return None
    return recognizer.feature(aligned)


def match_enrolled_student(live_feature, source="webcam"):
    conn = get_db()
    students = conn.execute("SELECT * FROM students").fetchall()
    conn.close()

    best_student = None
    best_score = -1.0
    second_best_score = -1.0

    for stu in students:
        emb_path = os.path.join("enrolled_faces", stu["embedding_file"])
        if not os.path.exists(emb_path):
            continue
        stored_feat = np.load(emb_path)
        score = recognizer.match(live_feature, stored_feat, cv2.FaceRecognizerSF_FR_COSINE)
        if score > best_score:
            second_best_score = best_score
            best_score = score
            best_student = dict(stu)
        elif score > second_best_score:
            second_best_score = score

    threshold = COSINE_THRESHOLD_ESP32 if source == "esp32" else COSINE_THRESHOLD_WEBCAM
    if best_student and best_score >= threshold:
        if second_best_score > 0 and (best_score - second_best_score) < SECOND_BEST_MARGIN:
            return None, best_score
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
    feat = extract_embedding(frame, face, source=source)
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
    """Instant face recognition & liveness flow with strict framing and multi-frame confirmation."""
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

    # Do not classify partial/off-center heads as UNKNOWN; guide user into the frame first
    if not is_face_well_framed(primary_face, frame.shape):
        _unknown_streak["count"] = 0
        return {
            "status": "NO_FACE",
            "alignment_hint": alignment_hint,
            "message": alignment_hint,
        }, None, frame

    live_faces = [f for f in faces if is_live_face(frame, f, source=source)]
    if len(live_faces) == 0:
        _unknown_streak["count"] = 0
        return {
            "status": "SPOOF",
            "alignment_hint": alignment_hint,
            "message": f"Spoof blocked - {alignment_hint}",
        }, None, frame

    face = max(live_faces, key=lambda f: float(f[2]) * float(f[3]))
    alignment_hint = compute_face_alignment_guidance(face, frame.shape)
    feat = extract_embedding(frame, face, source=source)
    if feat is None:
        return {
            "status": "NO_FACE",
            "alignment_hint": alignment_hint,
            "message": alignment_hint,
        }, None, frame

    now = time.time()
    student, sim = match_enrolled_student(feat, source=source)
    if student is None:
        _presence_streak["count"] = 0
        _presence_streak["student_id"] = None
        if (now - _unknown_streak["last_seen"]) <= 2.5:
            _unknown_streak["count"] += 1
        else:
            _unknown_streak["count"] = 1
        _unknown_streak["last_seen"] = now

        if _unknown_streak["count"] < 3:
            return {
                "status": "NO_FACE",
                "alignment_hint": "Hold Still...",
                "message": "Hold Still...",
            }, None, frame

        _unknown_streak["count"] = 0
        return {
            "status": "UNKNOWN",
            "alignment_hint": "",
            "message": f"Unregistered face ({sim:.2f})",
        }, None, frame

    # Enrolled student matched — reset unknown counter and require 2 consecutive frames
    _unknown_streak["count"] = 0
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
            "alignment_hint": "Hold Still...",
            "message": f"{student['full_name']} - Hold Still...",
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

    sorted_faces = sorted(faces, key=lambda f: float(f[2]) * float(f[3]), reverse=True)
    for face in sorted_faces:
        if not is_live_face(frame, face, source="esp32"):
            continue
        feat = extract_embedding(frame, face, source="esp32")
        if feat is None:
            continue
        student, _ = match_enrolled_student(feat, source="esp32")
        if student:
            return student, frame

    return None, frame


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
    _unknown_streak["count"] = 0
    _unknown_streak["last_seen"] = 0.0