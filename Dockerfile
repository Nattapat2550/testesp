FROM python:3.11-slim

WORKDIR /app

# ติดตั้ง dependencies ตามเดิม (ต้องทำตอนยังเป็น root)
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt

# 1. สร้าง user ใหม่ชื่อ appuser (non-root) และกำหนดสิทธิ์โฟลเดอร์ /app
RUN useradd --create-home --shell /bin/bash appuser \
    && chown -R appuser:appuser /app

COPY --chown=appuser:appuser . .

# 2. สลับไปใช้งาน appuser แทน root
USER appuser

CMD ["python", "vision_worker.py"]