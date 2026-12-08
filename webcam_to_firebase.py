"""ส่งภาพจากเว็บแคมขึ้น Firebase /camera/latest แทน ESP32-CAM + gateway (ใช้ทดสอบ)

รูปแบบข้อมูลเหมือนที่ gateway เขียน: {"img": <base64 JPEG>, "ts": <epoch วินาที>}
vision_worker.py และ docs/dashboard.html อ่านต่อได้ทันทีโดยไม่ต้องแก้

ใช้ env ชุดเดียวกับ vision_worker.py:
    FIREBASE_DB_URL, FIREBASE_API_KEY, FIREBASE_EMAIL, FIREBASE_PASSWORD
    (หรือ FIREBASE_AUTH_TOKEN แทน 3 ตัวหลัง)

ตัวอย่าง:
    python webcam_to_firebase.py                 # เว็บแคมตัวแรก ส่งทุก 1 วินาที
    python webcam_to_firebase.py --source 1      # เว็บแคมตัวที่สอง
    python webcam_to_firebase.py --interval 2 --show
    python webcam_to_firebase.py --source testimage/a.jpg --once
"""

import argparse
import base64
import json
import os
import time
import urllib.error
import urllib.parse
import urllib.request

import cv2


def load_env_file(path: str) -> None:
    if not os.path.isfile(path):
        return
    with open(path, encoding="utf-8-sig") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            key, val = line.split("=", 1)
            key = key.strip().removeprefix("export ").strip()
            val = val.strip().strip('"').strip("'")
            os.environ.setdefault(key, val)


load_env_file(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".env"))

DB_URL = os.getenv("FIREBASE_DB_URL", "").rstrip("/")
AUTH_TOKEN = os.getenv("FIREBASE_AUTH_TOKEN", "")
API_KEY = os.getenv("FIREBASE_API_KEY", "")
EMAIL = os.getenv("FIREBASE_EMAIL", "")
PASSWORD = os.getenv("FIREBASE_PASSWORD", "")
SIGN_IN_URL = os.getenv(
    "FIREBASE_SIGN_IN_URL",
    "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword",
)

_token = ""
_token_exp = 0.0


def get_token(force: bool = False) -> str:
    global _token, _token_exp
    if AUTH_TOKEN:
        return AUTH_TOKEN
    if not (API_KEY and EMAIL and PASSWORD):
        return ""
    if _token and not force and time.time() < _token_exp:
        return _token
    body = json.dumps(
        {"email": EMAIL, "password": PASSWORD, "returnSecureToken": True}
    ).encode()
    req = urllib.request.Request(
        SIGN_IN_URL + "?key=" + urllib.parse.quote(API_KEY),
        data=body,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=10) as resp:
        data = json.loads(resp.read())
    _token = data["idToken"]
    _token_exp = time.time() + int(data.get("expiresIn", 3600)) - 300
    return _token


def put_latest(img_b64: str, ts: int) -> int:
    url = f"{DB_URL}/camera/latest.json"
    for attempt in range(2):
        token = get_token(force=attempt > 0)
        full = url + ("?" + urllib.parse.urlencode({"auth": token}) if token else "")
        req = urllib.request.Request(
            full,
            data=json.dumps({"img": img_b64, "ts": ts}).encode(),
            headers={"Content-Type": "application/json"},
            method="PUT",
        )
        try:
            with urllib.request.urlopen(req, timeout=10) as resp:
                return resp.status
        except urllib.error.HTTPError as e:
            if e.code in (401, 403) and attempt == 0 and not AUTH_TOKEN:
                continue
            return e.code
    return 0


def open_source(src: str):
    cap = cv2.VideoCapture(int(src) if src.isdigit() else src)
    if not cap.isOpened():
        raise SystemExit(f"เปิดกล้อง/ไฟล์ไม่ได้: {src}")
    return cap


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--source", default="0", help="เลขเว็บแคม (0, 1, ...) หรือ path ภาพ/วิดีโอ")
    p.add_argument("--interval", type=float, default=1.0, help="วินาทีระหว่างภาพ")
    p.add_argument("--width", type=int, default=640)
    p.add_argument("--height", type=int, default=480)
    p.add_argument("--quality", type=int, default=70, help="คุณภาพ JPEG 1-100")
    p.add_argument("--once", action="store_true", help="ส่งภาพเดียวแล้วจบ")
    p.add_argument("--show", action="store_true", help="เปิดหน้าต่างพรีวิว (กด q เพื่อออก)")
    a = p.parse_args()

    if not DB_URL:
        raise SystemExit("ยังไม่ได้ตั้ง FIREBASE_DB_URL")
    if not (AUTH_TOKEN or (API_KEY and EMAIL and PASSWORD)):
        print("[warn] ไม่ได้ตั้งค่าล็อกอิน Firebase จะส่งแบบไม่มี auth")

    is_still = os.path.isfile(a.source) and cv2.imread(a.source) is not None
    cap = None if is_still else open_source(a.source)
    still = cv2.imread(a.source) if is_still else None
    if cap is not None:
        cap.set(cv2.CAP_PROP_FRAME_WIDTH, a.width)
        cap.set(cv2.CAP_PROP_FRAME_HEIGHT, a.height)
        for _ in range(5):
            cap.read()

    print("ส่งภาพไป /camera/latest ... (Ctrl+C เพื่อหยุด)")
    sent = 0
    try:
        while True:
            t0 = time.time()
            if cap is not None:
                ok, frame = cap.read()
                if not ok:
                    print("[warn] อ่านเฟรมไม่ได้")
                    time.sleep(0.5)
                    continue
            else:
                frame = still.copy()
            if frame.shape[1] != a.width or frame.shape[0] != a.height:
                frame = cv2.resize(frame, (a.width, a.height))
            ok, buf = cv2.imencode(".jpg", frame, [cv2.IMWRITE_JPEG_QUALITY, a.quality])
            if not ok:
                continue
            img_b64 = base64.b64encode(buf.tobytes()).decode("ascii")
            try:
                status = put_latest(img_b64, int(time.time()))
            except Exception as e:
                status = f"error {e}"
            sent += 1
            ms = round((time.time() - t0) * 1000)
            print(f"[{sent}] HTTP {status}  {len(buf)} bytes  {ms} ms")
            if status in (401, 403):
                print("  -> บัญชีนี้ไม่มีสิทธิ์เขียน /camera/latest ใช้อีเมล/รหัสชุดเดียวกับ secrets.h ของ gateway")
            if a.show:
                cv2.imshow("webcam -> firebase", frame)
                if cv2.waitKey(1) & 0xFF == ord("q"):
                    break
            if a.once:
                break
            time.sleep(max(0.0, a.interval - (time.time() - t0)))
    except KeyboardInterrupt:
        pass
    finally:
        if cap is not None:
            cap.release()
        if a.show:
            cv2.destroyAllWindows()


if __name__ == "__main__":
    main()
