import base64
import io
import json
import os
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any

import cv2
import numpy as np
from ultralytics import YOLO

# ==============================================================================
# การตั้งค่าผ่าน Environment Variables (ตั้งค่าในหน้าเว็บ Render / Cloud)
# ==============================================================================
FIREBASE_DB_URL = os.getenv(
    "FIREBASE_DB_URL",
    "https://your-project-id-default-rtdb.asia-southeast1.firebasedatabase.app",
).rstrip("/")
# ใส่ Firebase Database Secret หรือ Web API Key + Email/Password เพื่อขอ idToken อัตโนมัติ
FIREBASE_AUTH_TOKEN = os.getenv("FIREBASE_AUTH_TOKEN", "")
FIREBASE_API_KEY = os.getenv("FIREBASE_API_KEY", "")
FIREBASE_EMAIL = os.getenv("FIREBASE_EMAIL", "")
FIREBASE_PASSWORD = os.getenv("FIREBASE_PASSWORD", "")

MODEL_PATH = os.getenv("YOLO_MODEL_PATH", "best.pt")
CONF_THRESHOLD = float(os.getenv("YOLO_CONF_THRESHOLD", "0.45"))
POLL_INTERVAL_SEC = float(os.getenv("POLL_INTERVAL_SEC", "0.5"))

# เปิด/ปิด การส่งคำสั่งขับเคลื่อนหุ่นยนต์อัตโนมัติเมื่อเจอเป้าหมาย (true/false)
AUTO_CONTROL_ENABLED = os.getenv("AUTO_CONTROL_ENABLED", "true").lower() == "true"
# ขนาดพื้นที่กรอบ (area ratio) ที่ถือว่าหุ่นยนต์เข้าใกล้เป้าหมายพอที่จะสั่งหยิบแล้ว
PICKUP_AREA_THRESHOLD = float(os.getenv("PICKUP_AREA_THRESHOLD", "0.18"))

# (ตัวเลือกเสริม) URL สำหรับส่งข้อมูลขึ้น Cloud แห่งที่ 2 เช่น ThingSpeak หรือ Google Apps Script
SECOND_CLOUD_WEBHOOK = os.getenv("SECOND_CLOUD_WEBHOOK", "")

# ==============================================================================
# ระบบจัดการ Firebase Auth Token อัตโนมัติ (รองรับทั้ง Secret และ Email/Pass)
# ==============================================================================
_cached_id_token: str = ""
_token_expires_at: float = 0.0


def get_auth_token() -> str:
    global _cached_id_token, _token_expires_at

    if FIREBASE_AUTH_TOKEN:
        return FIREBASE_AUTH_TOKEN

    if not (FIREBASE_API_KEY and FIREBASE_EMAIL and FIREBASE_PASSWORD):
        return ""

    if _cached_id_token and time.time() < _token_expires_at:
        return _cached_id_token

    url = (
        "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key="
        + urllib.parse.quote(FIREBASE_API_KEY)
    )
    payload = json.dumps(
        {
            "email": FIREBASE_EMAIL,
            "password": FIREBASE_PASSWORD,
            "returnSecureToken": True,
        }
    ).encode("utf-8")

    req = urllib.request.Request(
        url, data=payload, headers={"Content-Type": "application/json"}, method="POST"
    )
    with urllib.request.urlopen(req, timeout=10) as resp:
        data = json.loads(resp.read().decode("utf-8"))
        _cached_id_token = data["idToken"]
        _token_expires_at = time.time() + int(data.get("expiresIn", 3600)) - 300
        return _cached_id_token


def build_url(path: str) -> str:
    clean = path.strip("/")
    url = f"{FIREBASE_DB_URL}/{clean}.json"
    token = get_auth_token()
    if token:
        url += "?" + urllib.parse.urlencode({"auth": token})
    return url


def fb_get(path: str) -> Any:
    req = urllib.request.Request(build_url(path), method="GET")
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            raw = resp.read().decode("utf-8")
            return json.loads(raw) if raw else None
    except Exception as e:
        print(f"[FB GET Error] {path}: {e}")
        return None


def fb_put(path: str, data: dict[str, Any]) -> bool:
    body = json.dumps(data).encode("utf-8")
    req = urllib.request.Request(
        build_url(path),
        data=body,
        headers={"Content-Type": "application/json"},
        method="PUT",
    )
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            return 200 <= resp.status < 300
    except Exception as e:
        print(f"[FB PUT Error] {path}: {e}")
        return False


def fb_post(path: str, data: dict[str, Any]) -> bool:
    body = json.dumps(data).encode("utf-8")
    req = urllib.request.Request(
        build_url(path),
        data=body,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            return 200 <= resp.status < 300
    except Exception as e:
        print(f"[FB POST Error] {path}: {e}")
        return False


def push_second_cloud(summary: dict[str, Any]) -> None:
    """ส่งข้อมูลดิบ/ผลลัพธ์ขึ้น Cloud แห่งที่ 2 (ตามเกณฑ์ Multi-Cloud Storage)"""
    if not SECOND_CLOUD_WEBHOOK:
        return
    try:
        body = json.dumps(summary).encode("utf-8")
        req = urllib.request.Request(
            SECOND_CLOUD_WEBHOOK,
            data=body,
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        urllib.request.urlopen(req, timeout=5).read()
    except Exception as e:
        print(f"[Second Cloud Warn] {e}")


# ==============================================================================
# ฟังก์ชันประมวลผลภาพและตัดสินใจสั่งการหุ่นยนต์
# ==============================================================================
def make_cam_key(cam: dict[str, Any]) -> str:
    """สร้าง Key เฉพาะของภาพให้ตรงกับฟังก์ชัน camKey() ใน dashboard.html"""
    img = cam.get("img", "")
    ts = cam.get("ts", 0)
    if not img:
        return ""
    return f"{ts}:{len(img)}:{img[-24:]}"


def decode_jpeg_b64(b64_str: str) -> np.ndarray | None:
    try:
        if "," in b64_str:
            b64_str = b64_str.split(",", 1)[1]
        raw = base64.b64decode(b64_str)
        arr = np.frombuffer(raw, dtype=np.uint8)
        return cv2.imdecode(arr, cv2.IMREAD_COLOR)
    except Exception as e:
        print(f"[Decode Error] {e}")
        return None


def encode_jpeg_b64(bgr_img: np.ndarray, quality: int = 75) -> str:
    ok, buf = cv2.imencode(".jpg", bgr_img, [int(cv2.IMWRITE_JPEG_QUALITY), quality])
    if not ok:
        return ""
    return base64.b64encode(buf.tobytes()).decode("ascii")


def decide_robot_action(cx: float, area: float) -> str:
    """
    ตัดสินใจเลือกคำสั่งให้ตรงกับ COMMANDS ใน index.html:
    - cx อยู่ในช่วง [-1.0, 1.0] (ลบ=ซ้าย, บวก=ขวา)
    - area คือสัดส่วนพื้นที่กรอบเทียบกับภาพทั้งหมด [0.0, 1.0]
    """
    if cx < -0.20:
        return "turn_front_left"
    if cx > 0.20:
        return "turn_front_right"
    if area >= PICKUP_AREA_THRESHOLD:
        return "arm_close"  # เข้าใกล้พอแล้ว สั่งกริปเปอร์คีบวัตถุ
    return "forward"


def main() -> None:
    model_file = Path(MODEL_PATH)
    if not model_file.exists():
        raise FileNotFoundError(f"ไม่พบไฟล์โมเดล: {model_file.resolve()}")

    print(f"[Cloud Worker] กำลังโหลดโมเดล {model_file}...")
    model = YOLO(str(model_file))
    print(f"[Cloud Worker] พร้อมทำงาน! Classes: {model.names}")

    last_cam_key = ""
    last_cmd_ts = 0.0

    while True:
        try:
            cam = fb_get("/camera/latest")
            if isinstance(cam, dict) and cam.get("img"):
                src_key = make_cam_key(cam)

                if src_key and src_key != last_cam_key:
                    t0 = time.perf_counter()
                    frame = decode_jpeg_b64(cam["img"])

                    if frame is not None:
                        h, w = frame.shape[:2]
                        results = model.predict(
                            source=frame, conf=CONF_THRESHOLD, verbose=False
                        )
                        infer_ms = round((time.perf_counter() - t0) * 1000, 1)

                        best_det = None
                        annotated = frame.copy()

                        for box in results[0].boxes:
                            cls_id = int(box.cls[0].item())
                            conf = float(box.conf[0].item())
                            x1, y1, x2, y2 = [int(v) for v in box.xyxy[0].tolist()]
                            label = model.names.get(cls_id, str(cls_id))

                            # วาดกรอบลงบนภาพสำหรับส่งกลับไปโชว์บน Dashboard
                            cv2.rectangle(annotated, (x1, y1), (x2, y2), (16, 185, 129), 2)
                            cv2.putText(
                                annotated,
                                f"{label} {int(conf * 100)}%",
                                (x1, max(18, y1 - 6)),
                                cv2.FONT_HERSHEY_SIMPLEX,
                                0.55,
                                (16, 185, 129),
                                2,
                            )

                            # คำนวณพิกัดกึ่งกลางแบบ Normalize (-1.0 ถึง +1.0)
                            cx = round(((x1 + x2) / 2.0 - (w / 2.0)) / (w / 2.0), 3)
                            cy = round(((y1 + y2) / 2.0 - (h / 2.0)) / (h / 2.0), 3)
                            area = round(((x2 - x1) * (y2 - y1)) / float(w * h), 4)

                            if best_det is None or conf > best_det["conf"]:
                                best_det = {
                                    "found": True,
                                    "label": label,
                                    "conf": round(conf, 3),
                                    "cx": cx,
                                    "cy": cy,
                                    "area": area,
                                }

                        now_sec = int(time.time())
                        if best_det is None:
                            det_payload = {
                                "found": False,
                                "infer_ms": infer_ms,
                                "done_at": now_sec,
                                "src_key": src_key,
                            }
                        else:
                            det_payload = {
                                **best_det,
                                "infer_ms": infer_ms,
                                "done_at": now_sec,
                                "src_key": src_key,
                            }

                        # 1. อัปเดตผลลัพธ์ลง /vision/result (ตรงกับ renderDetection ใน dashboard.html)
                        fb_put("/vision/result", det_payload)

                        # 2. อัปเดตภาพที่มีกรอบลง /vision/annotated (ตรงกับ renderCamera ใน dashboard.html)
                        ann_b64 = encode_jpeg_b64(annotated)
                        if ann_b64:
                            fb_put(
                                "/vision/annotated",
                                {
                                    "img": ann_b64,
                                    "src_key": src_key,
                                    "ts": now_sec,
                                },
                            )

                        # 3. ตัดสินใจส่งคำสั่งควบคุมหุ่นยนต์เข้า /commands/pending
                        if (
                            AUTO_CONTROL_ENABLED
                            and best_det is not None
                            and (time.time() - last_cmd_ts) >= 1.2
                        ):
                            action = decide_robot_action(best_det["cx"], best_det["area"])
                            fb_post(
                                "/commands/pending",
                                {
                                    "action": action,
                                    "text": f"ai_auto:{best_det['label']}",
                                    "source": "cloud_vision",
                                    "ts": now_sec,
                                },
                            )
                            last_cmd_ts = time.time()
                            print(
                                f"[AI Action] เจอ {best_det['label']} (cx={best_det['cx']}, area={best_det['area']}) -> สั่ง {action}"
                            )
                        else:
                            print(
                                f"[AI Processed] found={det_payload['found']} ({infer_ms} ms)"
                            )

                        # 4. ส่งข้อมูลสรุปขึ้น Cloud แห่งที่ 2 (ถ้าตั้งค่า Webhook ไว้)
                        push_second_cloud(det_payload)
                        last_cam_key = src_key

        except Exception as e:
            print(f"[Loop Error] {e}")

        time.sleep(POLL_INTERVAL_SEC)


if __name__ == "__main__":
    main()