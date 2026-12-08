import base64
import io
import json
import os
import time
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any

import numpy as np
from PIL import Image, ImageDraw
from ultralytics import YOLO

from firebase_http import SIGN_IN_URL, database_url, open_https, require_config

# ==============================================================================
# การตั้งค่าผ่าน Environment Variables บน Railway
# ==============================================================================
FIREBASE_DB_URL = os.getenv(
    "FIREBASE_DB_URL",
    "https://your-project-id-default-rtdb.asia-southeast1.firebasedatabase.app",
).rstrip("/")
FIREBASE_AUTH_TOKEN = os.getenv("FIREBASE_AUTH_TOKEN", "")
FIREBASE_API_KEY = os.getenv("FIREBASE_API_KEY", "")
FIREBASE_EMAIL = os.getenv("FIREBASE_EMAIL", "")
FIREBASE_PASSWORD = os.getenv("FIREBASE_PASSWORD", "")

MODEL_PATH = os.getenv("YOLO_MODEL_PATH", "best.pt")
CONF_THRESHOLD = float(os.getenv("YOLO_CONF_THRESHOLD", "0.45"))
POLL_INTERVAL_SEC = float(os.getenv("POLL_INTERVAL_SEC", "0.35"))

AUTO_CONTROL_ENABLED = os.getenv("AUTO_CONTROL_ENABLED", "true").lower() == "true"
AUTO_SEARCH_ENABLED = os.getenv("AUTO_SEARCH_ENABLED", "false").lower() == "true"
TELEMETRY_NODE_ID = os.getenv("TELEMETRY_NODE_ID", "robot_main")

# เกณฑ์ระยะจาก Ultrasonic (หน่วย cm — ใช้เมื่อบอร์ดส่งค่าเข้ามาสดไม่เกิน 10 วินาที)
US_PICK_MIN_CM = float(os.getenv("US_PICK_MIN_CM", "6.0"))    # ผ่อนจาก 10
US_PICK_MAX_CM = float(os.getenv("US_PICK_MAX_CM", "25.0"))   # ผ่อนจาก 18

# เกณฑ์สำรองจากขนาดกรอบภาพ (ใช้เมื่อไม่มีค่า Ultrasonic หรือเทสต์ผ่าน Mock Webcam)
PICKUP_AREA_MIN = float(os.getenv("PICKUP_AREA_MIN", "0.03"))   # ผ่อนจาก 0.045
PICKUP_AREA_MAX = float(os.getenv("PICKUP_AREA_MAX", "0.45"))   # ผ่อนจาก 0.22

# เกณฑ์จัดแนวแกน X (-1.0 ซ้ายสุด ถึง +1.0 ขวาสุด)
CX_CENTER_TOL = float(os.getenv("CX_CENTER_TOL", "0.30"))     # ผ่อนจาก 0.14: เบี้ยวได้ +/-30% ก็คีบ
CX_SLIDE_TOL = float(os.getenv("CX_SLIDE_TOL", "0.35"))       # เอียงปานกลาง -> สไลด์ข้าง/เฉียง
CMD_COOLDOWN_SEC = float(os.getenv("CMD_COOLDOWN_SEC", "0.75"))

SECOND_CLOUD_WEBHOOK = os.getenv("SECOND_CLOUD_WEBHOOK", "")

# ==============================================================================
# ระบบจัดการ Firebase Auth Token อัตโนมัติ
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
        SIGN_IN_URL + "?key="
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
    with open_https(req, timeout=10) as resp:
        data = json.loads(resp.read().decode("utf-8"))
        _cached_id_token = data["idToken"]
        _token_expires_at = time.time() + int(data.get("expiresIn", 3600)) - 300
        return _cached_id_token


def build_url(path: str) -> str:
    return database_url(FIREBASE_DB_URL, path, get_auth_token())


def fb_get(path: str) -> Any:
    try:
        req = urllib.request.Request(build_url(path), method="GET")
        with open_https(req, timeout=10) as resp:
            raw = resp.read().decode("utf-8")
            return json.loads(raw) if raw else None
    except Exception as e:
        print(f"[FB GET Error] {path}: {type(e).__name__}")
        return None


def fb_put(path: str, data: dict[str, Any]) -> bool:
    body = json.dumps(data).encode("utf-8")
    try:
        req = urllib.request.Request(
            build_url(path), data=body, headers={"Content-Type": "application/json"}, method="PUT"
        )
        with open_https(req, timeout=10) as resp:
            return 200 <= resp.status < 300
    except Exception as e:
        print(f"[FB PUT Error] {path}: {type(e).__name__}")
        return False


def fb_post(path: str, data: dict[str, Any]) -> bool:
    body = json.dumps(data).encode("utf-8")
    try:
        req = urllib.request.Request(
            build_url(path), data=body, headers={"Content-Type": "application/json"}, method="POST"
        )
        with open_https(req, timeout=10) as resp:
            return 200 <= resp.status < 300
    except Exception as e:
        print(f"[FB POST Error] {path}: {type(e).__name__}")
        return False


def push_second_cloud(summary: dict[str, Any]) -> None:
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
        with open_https(req, timeout=5) as resp:
            resp.read()
    except Exception as e:
        print(f"[Second Cloud Warn] {type(e).__name__}")


# ==============================================================================
# จัดการภาพและสมองกลตัดสินใจ (Sensor Fusion + State Machine)
# ==============================================================================
def make_cam_key(cam: dict[str, Any]) -> str:
    img = cam.get("img", "")
    ts = cam.get("ts", 0)
    if not img:
        return ""
    return f"{ts}:{len(img)}:{img[-24:]}"


def decode_jpeg_b64(b64_str: str) -> Image.Image | None:
    try:
        if "," in b64_str:
            b64_str = b64_str.split(",", 1)[1]
        raw = base64.b64decode(b64_str)
        return Image.open(io.BytesIO(raw)).convert("RGB")
    except Exception as e:
        print(f"[Decode Error] {e}")
        return None


def encode_jpeg_b64(pil_img: Image.Image, quality: int = 75) -> str:
    buf = io.BytesIO()
    pil_img.save(buf, format="JPEG", quality=quality)
    return base64.b64encode(buf.getvalue()).decode("ascii")


def get_fresh_ultrasonic(telemetry: Any) -> float | None:
    """ดึงระยะ Ultrasonic (cm) เฉพาะข้อมูลที่ส่งมาใหม่ไม่เกิน 10 วินาที"""
    if not isinstance(telemetry, dict):
        return None
    ts = telemetry.get("ts", 0)
    dist = telemetry.get("ultrasonic_cm")
    if isinstance(dist, (int, float)) and dist > 0 and (time.time() - ts) <= 10:
        return float(dist)
    return None


def plan_smart_actions(cx: float, area: float, dist_cm: float | None) -> tuple[str, list[str], str]:
    """
    คืนค่า (state_name, action_list, reason)
    ใช้คำสั่งจริงทั้งหมดจาก index.html:
    - ฐานล้อ: forward, backward, spin_left, spin_right, slide_left, slide_right,
             slide_front_left, slide_front_right, stop
    - แขนกล: arm_open, arm_down, arm_close, arm_up
    """
    # 1. ประเมินระยะห่าง (ใช้ Ultrasonic ก่อนถ้ามี, ไม่งั้นใช้พื้นที่กรอบภาพ area)
    # แบบผ่อนปรน: ผ่านเกณฑ์ "อย่างใดอย่างหนึ่ง" (Ultrasonic หรือขนาดกรอบ) ก็ถือว่าอยู่ในระยะคีบ
    area_ok = PICKUP_AREA_MIN <= area <= PICKUP_AREA_MAX
    us_ok = dist_cm is not None and US_PICK_MIN_CM <= dist_cm <= US_PICK_MAX_CM
    in_pickup_range = area_ok or us_ok

    # ถอยหลังเฉพาะตอนใกล้เกินจริงๆ ทั้งสองเกณฑ์ (ไม่มี Ultrasonic ก็ดูแค่ area)
    area_too_close = area > PICKUP_AREA_MAX
    us_too_close = dist_cm is not None and dist_cm < US_PICK_MIN_CM
    too_close = (area_too_close and us_too_close) if dist_cm is not None else area_too_close

    range_info = f"area={area:.4f}" + (f", US={dist_cm:.1f}cm" if dist_cm is not None else "")

    # 2. กรณีเข้าใกล้เกินไป -> ถอยหลังตรงเพื่อเปิดระยะให้แขนกลกางได้
    if too_close:
        return ("TOO_CLOSE", ["backward"], f"ใกล้เกินไป ({range_info}) -> ถอยจัดระยะ")

    # 3. กรณีอยู่ในระยะคีบพอดีแล้ว
    if in_pickup_range:
        # ถ้ายังไม่ตรงกลางแป๊ะ ให้สไลด์ข้าง (Mecanum Strafe) ปรับตำแหน่งโดยไม่เสียระยะ
        if cx < -CX_CENTER_TOL:
            return ("FINE_ALIGN", ["slide_left"], f"ระยะได้แล้ว ({range_info}) แต่เบี้ยวซ้าย (cx={cx}) -> สไลด์ซ้าย")
        if cx > CX_CENTER_TOL:
            return ("FINE_ALIGN", ["slide_right"], f"ระยะได้แล้ว ({range_info}) แต่เบี้ยวขวา (cx={cx}) -> สไลด์ขวา")

        # ตรงกลาง + ระยะพอดี -> สั่งชุดคำสั่งหยุดและหยิบอัตโนมัติ 5 จังหวะ!
        pick_sequence = ["stop", "arm_open", "arm_down", "arm_close", "arm_up"]
        return ("PICK_SEQUENCE", pick_sequence, f"ตรงเป้า ({range_info}, cx={cx}) -> หยุดและคีบอัตโนมัติ")

    # 4. กรณียังอยู่ไกล (ต้องเคลื่อนที่เข้าหาเป้าหมาย)
    if cx < -CX_SLIDE_TOL:
        return ("TRACK_SPIN", ["spin_left"], f"เป้าหมายอยู่ซ้ายมาก (cx={cx}) -> หมุนตัวซ้าย")
    if cx > CX_SLIDE_TOL:
        return ("TRACK_SPIN", ["spin_right"], f"เป้าหมายอยู่ขวามาก (cx={cx}) -> หมุนตัวขวา")

    if cx < -CX_CENTER_TOL:
        return ("APPROACH_DIAG", ["slide_front_left"], f"เข้าหาเฉียงซ้าย (cx={cx}, {range_info})")
    if cx > CX_CENTER_TOL:
        return ("APPROACH_DIAG", ["slide_front_right"], f"เข้าหาเฉียงขวา (cx={cx}, {range_info})")

    return ("APPROACH_FORWARD", ["forward"], f"ตรงกลางแล้ว เดินหน้าเข้าหา ({range_info})")


def dispatch_actions(actions: list[str], label: str, state_name: str, now_sec: int) -> None:
    for idx, act in enumerate(actions):
        fb_post(
            "/commands/pending",
            {
                "action": act,
                "text": f"ai_{state_name.lower()}:{label}",
                "source": "cloud_vision",
                "ts": now_sec,
            },
        )
        # เว้นจังหวะสั้นๆ ระหว่างชุดคำสั่งแขนกลเพื่อให้บอร์ด Gateway รับเรียงตามลำดับไม่ชนกัน
        if idx < len(actions) - 1:
            time.sleep(0.35)


def main() -> None:
    try:
        require_config(FIREBASE_DB_URL, FIREBASE_AUTH_TOKEN, FIREBASE_API_KEY, FIREBASE_EMAIL, FIREBASE_PASSWORD)
    except ValueError as e:
        raise SystemExit(str(e)) from None
    model_file = Path(MODEL_PATH)
    if not model_file.exists():
        raise FileNotFoundError(f"ไม่พบไฟล์โมเดล: {model_file.resolve()}")

    print(f"[Cloud Worker] กำลังโหลดโมเดล {model_file}...")
    model = YOLO(str(model_file))
    print(f"[Cloud Worker] พร้อมทำงาน! Classes: {model.names}")

    last_cam_key = ""
    last_cmd_ts = 0.0
    holding_until = 0.0  # หน่วงเวลาหลังสั่งคีบเสร็จ ป้องกันสั่งคีบซ้ำทันที
    lost_frames = 0

    while True:
        try:
            cam = fb_get("/camera/latest")
            if isinstance(cam, dict) and cam.get("img"):
                src_key = make_cam_key(cam)

                if src_key and src_key != last_cam_key:
                    t0 = time.perf_counter()
                    pil_img = decode_jpeg_b64(cam["img"])

                    if pil_img is not None:
                        w, h = pil_img.size
                        img_np = np.array(pil_img)

                        results = model.predict(
                            source=img_np, conf=CONF_THRESHOLD, verbose=False
                        )
                        infer_ms = round((time.perf_counter() - t0) * 1000, 1)

                        best_det = None
                        annotated = pil_img.copy()
                        draw = ImageDraw.Draw(annotated)

                        for box in results[0].boxes:
                            cls_id = int(box.cls[0].item())
                            conf = float(box.conf[0].item())
                            x1, y1, x2, y2 = [int(v) for v in box.xyxy[0].tolist()]
                            label = model.names.get(cls_id, str(cls_id))

                            draw.rectangle([x1, y1, x2, y2], outline=(16, 185, 129), width=3)
                            text_y = max(4, y1 - 16)
                            draw.rectangle(
                                [x1, text_y, x1 + len(label) * 7 + 42, text_y + 16],
                                fill=(16, 185, 129),
                            )
                            draw.text(
                                (x1 + 3, text_y + 2),
                                f"{label} {int(conf * 100)}%",
                                fill=(255, 255, 255),
                            )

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
                        telemetry = fb_get(f"/telemetry/latest/{TELEMETRY_NODE_ID}")
                        dist_cm = get_fresh_ultrasonic(telemetry)

                        if best_det is None:
                            lost_frames += 1
                            det_payload = {
                                "found": False,
                                "state": "SEARCHING" if AUTO_SEARCH_ENABLED else "IDLE",
                                "infer_ms": infer_ms,
                                "done_at": now_sec,
                                "src_key": src_key,
                            }
                        else:
                            lost_frames = 0
                            state_name, actions, reason = plan_smart_actions(
                                best_det["cx"], best_det["area"], dist_cm
                            )
                            det_payload = {
                                **best_det,
                                "state": state_name,
                                "planned_actions": actions,
                                "reason": reason,
                                "ultrasonic_cm": dist_cm,
                                "infer_ms": infer_ms,
                                "done_at": now_sec,
                                "src_key": src_key,
                            }

                        fb_put("/vision/result", det_payload)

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

                        # ตรวจสอบความปลอดภัย (E-Stop) ก่อนส่งคำสั่งทุกครั้ง
                        gw_status = fb_get("/status/gateway")
                        is_estop = isinstance(gw_status, dict) and bool(gw_status.get("estop"))

                        now_mono = time.time()
                        if AUTO_CONTROL_ENABLED and not is_estop and now_mono >= holding_until:
                            if best_det is not None and (now_mono - last_cmd_ts) >= CMD_COOLDOWN_SEC:
                                state_name = det_payload["state"]
                                actions = det_payload["planned_actions"]
                                dispatch_actions(actions, best_det["label"], state_name, now_sec)
                                last_cmd_ts = time.time()

                                if state_name == "PICK_SEQUENCE":
                                    # พัก 6 วินาทีหลังสั่งคีบเสร็จ เพื่อให้แขนกลทำงานครบและไม่คีบซ้ำ
                                    holding_until = time.time() + 6.0
                                    print(f"[AI PICK] {det_payload['reason']} -> ส่งชุดคำสั่ง {actions} (พัก 6 วิ)")
                                else:
                                    print(f"[AI Action] {det_payload['reason']} -> {actions[0]}")

                            elif (
                                best_det is None
                                and AUTO_SEARCH_ENABLED
                                and lost_frames >= 3
                                and (now_mono - last_cmd_ts) >= 1.5
                            ):
                                dispatch_actions(["spin_right"], "search", "SEARCHING", now_sec)
                                last_cmd_ts = time.time()
                                print("[AI Search] ไม่พบเป้าหมาย -> หมุนหา (spin_right)")
                        else:
                            print(f"[AI Processed] found={det_payload['found']} ({infer_ms} ms)")

                        push_second_cloud(det_payload)
                        last_cam_key = src_key

        except Exception as e:
            print(f"[Loop Error] {e}")

        time.sleep(POLL_INTERVAL_SEC)


if __name__ == "__main__":
    main()
