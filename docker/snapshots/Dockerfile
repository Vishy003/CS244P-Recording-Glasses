FROM python:3.12-slim
RUN pip install --no-cache-dir paho-mqtt==2.1.0
COPY service.py /app/service.py
CMD ["python", "-u", "/app/service.py"]
