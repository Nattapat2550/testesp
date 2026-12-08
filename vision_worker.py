"""
vision_worker.py — รอภาพใหม่จาก Firebase -> Detect ยางลบด้วย best.pt -> เขียนผลกลับ Firebase

ล็อกอินด้วยบัญชี Firebase สำหรับ vision worker ตามที่ตั้งค่าใน environment variables (ดู README.md)

ติดตั้ง:  python -m pip install ultralytics opencv-python numpy requests
ต้องมี:   best.pt
"""
import argparse
import base64
import logging
import os
import time
from functools import partial
from pathlib import Path
from urllib.parse import urlsplit

import cv2
import numpy as np
import requests
from ultralytics import YOLO

from robot_pickup.activity import activity_recorder
from robot_pickup.config import load_config
from robot_pickup.control.firebase_pickup import STATUS_PATH, FirebasePickup

MODEL_PATH = "best.pt"
CONF_TH = 0.5
POLL_SEC = 0.2            # เช็กภาพใหม่ทุกกี่วินาที
# class ใน best.pt ของเรา: "black-eraser", "wrapped eraser"
TARGET_CLASSES = {"black-eraser", "wrapped eraser"}


def load_firebase_config():
    names = ("FIREBASE_API_KEY", "FIREBASE_DB_URL", "FIREBASE_EMAIL", "FIREBASE_PASSWORD")
    values = [os.getenv(name, "") for name in names]
    missing = [name for name, value in zip(names, values) if not value.strip()]
    if missing:
        raise SystemExit("Set these Firebase environment variables: " + ", ".join(missing))

    api_key, db_url, email, password = values
    db_url = db_url.strip().rstrip("/")
    try:
        url = urlsplit(db_url)
        valid_url = (url.scheme == "https" and url.hostname and url.username is None and url.password is None
                     and not url.path and (url.port is None or url.port > 0)
                     and not any(c.isspace() or ord(c) < 32 or ord(c) == 127 or c in "?#\\" for c in db_url))
    except ValueError:
        valid_url = False
    if not valid_url:
        raise SystemExit("FIREBASE_DB_URL must be an HTTPS database root URL without credentials.")
    return api_key.strip(), db_url, email.strip(), password


# ---------------- Auth (เหมือนใน dashboard.html) ----------------
_tok = {"id": "", "refresh": "", "exp": 0}


def require_firebase_success(response):
    if not 200 <= response.status_code < 300:
        raise requests.HTTPError(response=response)


def firebase_error_message(error):
    if error.response is not None:
        return f"Firebase request failed (HTTP {error.response.status_code})."
    return "Firebase connection or response failed."


def update_token(response, id_field, refresh_field, expiry_field):
    try:
        data = response.json()
        id_token = data[id_field]
        refresh_token = data[refresh_field]
        expires_in = int(data.get(expiry_field, 3600))
    except (KeyError, TypeError, ValueError, OverflowError):
        raise requests.RequestException("Invalid Firebase authentication response.") from None
    _tok.update(id=id_token, refresh=refresh_token, exp=time.time() + expires_in - 300)


def sign_in():
    r = http.post(
        "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword",
        params={"key": API_KEY},
        json={"email": EMAIL, "password": PASSWORD, "returnSecureToken": True},
        timeout=15, allow_redirects=False)
    require_firebase_success(r)
    update_token(r, "idToken", "refreshToken", "expiresIn")
    print("ล็อกอินสำเร็จ")


def refresh():
    r = http.post("https://securetoken.googleapis.com/v1/token", params={"key": API_KEY},
                  data={"grant_type": "refresh_token", "refresh_token": _tok["refresh"]},
                  timeout=15, allow_redirects=False)
    if r.status_code >= 400:
        return sign_in()
    require_firebase_success(r)
    update_token(r, "id_token", "refresh_token", "expires_in")


def token():
    if not _tok["id"]:
        sign_in()
    elif time.time() > _tok["exp"]:
        refresh()
    return _tok["id"]


def db_request(method, path, *, timeout=15, **kwargs):
    for attempt in range(2):
        response = http.request(method, f"{DB_URL}{path}.json", params={"auth": token()}, timeout=timeout,
                                allow_redirects=False, **kwargs)
        if response.status_code != 401 or attempt:
            return response
        _tok["exp"] = 0


def db_get(path, *, timeout=15):
    response = db_request("GET", path, timeout=timeout)
    require_firebase_success(response)
    return response.json()


def db_put(path, data, *, timeout=15):
    require_firebase_success(db_request("PUT", path, json=data, timeout=timeout))


def write_pickup_status(data, *, claim=False):
    current = db_request("GET", STATUS_PATH, timeout=3, headers={"X-Firebase-ETag": "true"})
    require_firebase_success(current)
    existing, etag = current.json(), current.headers.get("ETag")
    same_session = isinstance(existing, dict) and existing.get("session") == data["session"]
    if same_session == claim:
        return False
    if not etag:
        raise requests.RequestException("Firebase did not return a pickup status ETag.")
    written = db_request("PUT", STATUS_PATH, timeout=3, headers={"If-Match": etag}, json=data)
    if written.status_code == 412:
        return False
    require_firebase_success(written)
    return True


# ---------------- Vision ----------------
def cam_key(data):
    """ต้องตรงกับ camKey() ใน dashboard.html: ts:ความยาว:ท้ายภาพ 24 ตัว
    (ts เป็นวินาที ถ่ายต่อเนื่องอาจได้ ts ซ้ำ เลยใช้ ts อย่างเดียวไม่ได้)"""
    img = data["img"]
    ts = data.get("ts")
    if isinstance(ts, float) and ts.is_integer():   # ให้เหมือน JS: 1795069482.0 -> 1795069482
        ts = int(ts)
    return f"{ts}:{len(img)}:{img[-24:]}"


def decode_img(b64: str):
    if b64.startswith("data:"):          # เผื่อมี prefix data:image/jpeg;base64,
        b64 = b64.split(",", 1)[1]
    buf = np.frombuffer(base64.b64decode(b64), np.uint8)
    return cv2.imdecode(buf, cv2.IMREAD_COLOR)   # BGR


def detect(img):
    h, w = img.shape[:2]
    r = model(img, conf=CONF_TH, verbose=False)[0]
    targets = []
    for box in r.boxes:
        name = model.names[int(box.cls)]
        conf = float(box.conf)
        if name not in TARGET_CLASSES:
            continue
        x1, y1, x2, y2 = map(float, box.xyxy[0])
        targets.append({
            "label": name,
            "conf": round(conf, 3),
            "bbox": [int(x1), int(y1), int(x2), int(y2)],
            "cx": round(((x1 + x2) / 2 / w) * 2 - 1, 3),
            "cy": round(((y1 + y2) / 2 / h) * 2 - 1, 3),
            "area": round((x2 - x1) * (y2 - y1) / (w * h), 4),
        })
    best = max(targets, key=lambda target: target["conf"], default=None)
    return best, (w, h), r, targets


def process(data, key):
    t0 = time.time()
    metadata = {field: data[field] for field in ("request_id", "capture_id", "captured_ms", "range") if field in data}
    try:
        img = decode_img(data["img"])
    except (ValueError, cv2.error):
        img = None
    if img is None:
        db_put("/vision/result", {**metadata, "src_key": key, "src_ts": data.get("ts"), "found": False,
                                  "error": "invalid camera image", "done_at": int(time.time())}, timeout=3)
        return
    best, (w, h), r, targets = detect(img)
    ts = data.get("ts")
    result = {
        **metadata,
        "src_ts": ts,
        "src_key": key,                       # ผูกกับภาพไหน
        "found": best is not None,
        "infer_ms": int((time.time() - t0) * 1000),
        "img_w": w,
        "img_h": h,
        "done_at": int(time.time()),
    }
    if "request_id" in metadata:
        result.update(targets_complete=len(targets) <= 32, targets=targets[:32])
    if best:
        result.update(best)
    db_put("/vision/result", result, timeout=3)
    print(time.strftime("%H:%M:%S"), "FOUND" if best else "-", best or "", f'{result["infer_ms"]}ms')

    # ส่งภาพที่วาดกรอบแล้วกลับไปให้ dashboard โชว์
    ok, jpg = cv2.imencode(".jpg", r.plot(), [cv2.IMWRITE_JPEG_QUALITY, 70])
    if ok:
        try:
            annotation = {"img": base64.b64encode(jpg).decode(), "ts": ts, "src_key": key}
            if "capture_id" in metadata:
                annotation["capture_id"] = metadata["capture_id"]
            db_put("/vision/annotated", annotation, timeout=3)
        except requests.RequestException as error:
            print(firebase_error_message(error))


def run_worker(pickup):
    try:
        previous = db_get("/vision/result", timeout=3)
    except requests.RequestException as error:
        print(firebase_error_message(error))
        previous = None
    last_image = (previous.get("capture_id") or previous.get("src_key")) if isinstance(previous, dict) else None
    print("รอภาพใหม่ที่ camera/latest ... (Ctrl+C เพื่อหยุด)")
    last_ts, n = object(), 0
    while True:
        try:
            if pickup:
                pickup.tick()
            # เช็กแค่ ts ก่อน (เบามาก) ถ้าเปลี่ยนค่อยโหลดภาพเต็ม
            # ts ซ้ำได้ถ้าถ่ายในวินาทีเดียวกัน -> ทุก ๆ 4 รอบโหลดภาพเต็มเช็กเผื่อ
            ts = db_get("/camera/latest/ts", timeout=3)
            n += 1
            if ts != last_ts or n % 4 == 0:
                data = db_get("/camera/latest", timeout=3)
                if isinstance(data, dict) and isinstance(data.get("img"), str) and data["img"]:
                    last_ts = data.get("ts")
                    key = cam_key(data)
                    identity = data.get("capture_id") or key
                    if identity != last_image:
                        last_image = identity
                        process(data, key)
        except requests.RequestException as error:
            if pickup:
                pickup.stop("Firebase communication failed")
            print(firebase_error_message(error))
            time.sleep(2)
        except (ValueError, RuntimeError, cv2.error) as error:
            if pickup:
                pickup.stop("vision processing failed")
            print(f"Vision processing failed ({type(error).__name__}).")
        time.sleep(POLL_SEC)


def main():
    global API_KEY, DB_URL, EMAIL, PASSWORD, http, model
    parser = argparse.ArgumentParser(description="Run the Firebase camera and vision worker.")
    parser.add_argument("--auto-pick-config", type=Path, help="Enable three-board pickup with a config/ JSON file")
    args = parser.parse_args()
    config = None
    if args.auto_pick_config:
        logging.basicConfig(level=logging.INFO)
        try:
            config = load_config(args.auto_pick_config)
        except (OSError, TypeError, ValueError) as error:
            parser.error(f"Could not read pickup configuration ({type(error).__name__}).")
    API_KEY, DB_URL, EMAIL, PASSWORD = load_firebase_config()
    with requests.Session() as session:
        http = session
        try:
            token()
        except requests.RequestException as error:
            raise SystemExit(firebase_error_message(error)) from None
        model = YOLO(MODEL_PATH)
        model(np.zeros((480, 640, 3), np.uint8), verbose=False)
        if config is None:
            run_worker(None)
            return
        with activity_recorder("hardware") as recorder:
            pickup = FirebasePickup(partial(db_get, timeout=3), partial(db_put, timeout=3), write_pickup_status,
                                    config.firebase_pickup, config.beam, config.target, activity=recorder)
            try:
                run_worker(pickup)
            finally:
                pickup.stop("vision worker stopped", aborted=True)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("หยุดแล้ว")
