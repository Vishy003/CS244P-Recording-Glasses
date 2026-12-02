"""Receive glasses preview snapshots over MQTT/TLS and serve the newest one to Grafana.

Topic: grp18/devices/<device-id>/snapshots/<recording-id>, payload: one JPEG.
Files: /data/<device-id>/<recording-id>.jpg, /data/latest.jpg, /data/latest.json.
HTTP (published on 127.0.0.1 only): /latest.jpg, /latest.json, /<device-id>/<recording-id>.jpg.
"""
import json
import os
import re
import ssl
import threading
import time
from datetime import datetime, timezone
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import paho.mqtt.client as mqtt

DATA = Path('/data')
TOPIC = 'grp18/devices/+/snapshots/+'
ID = re.compile(r'^[A-Za-z0-9_-]{1,40}$')
MAX_BYTES = 256 * 1024


def log(message):
    print(time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()), message, flush=True)


def write_atomic(path, data):
    tmp = path.with_suffix(path.suffix + '.tmp')
    tmp.write_bytes(data)
    os.replace(tmp, path)


def on_connect(client, userdata, flags, reason, properties):
    if reason.is_failure:
        log(f'MQTT connection refused: {reason}')
        return
    client.subscribe(TOPIC, qos=1)
    log('Connected; waiting for snapshots.')


def on_message(client, userdata, message):
    parts = message.topic.split('/')
    device, recording = parts[2], parts[4]
    jpeg = message.payload
    if not (ID.match(device) and ID.match(recording)):
        log(f'Ignored snapshot with unexpected topic {message.topic!r}.')
        return
    if not (0 < len(jpeg) <= MAX_BYTES and jpeg[:2] == b'\xff\xd8' and b'\xff\xd9' in jpeg[-16:]):
        log(f'Ignored invalid JPEG for {device}/{recording} ({len(jpeg)} bytes).')
        return
    folder = DATA / device
    folder.mkdir(parents=True, exist_ok=True)
    write_atomic(folder / f'{recording}.jpg', jpeg)
    write_atomic(DATA / 'latest.jpg', jpeg)
    info = {'device_id': device, 'recording_id': recording, 'bytes': len(jpeg),
            'received_utc': datetime.now(timezone.utc).isoformat(timespec='seconds')}
    write_atomic(DATA / 'latest.json', json.dumps(info).encode())
    log(f'Saved snapshot {device}/{recording}.jpg ({len(jpeg)} bytes).')


class Handler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(DATA), **kwargs)

    def end_headers(self):
        self.send_header('Cache-Control', 'no-store')
        super().end_headers()

    def list_directory(self, path):  # no directory listings
        self.send_error(404)

    def log_message(self, *args):
        pass


def main():
    DATA.mkdir(parents=True, exist_ok=True)
    threading.Thread(target=ThreadingHTTPServer(('0.0.0.0', 8090), Handler).serve_forever,
                     daemon=True).start()
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id='group18-snapshots')
    client.username_pw_set('ingest', os.environ['MQTT_INGEST_PASSWORD'])
    client.tls_set(ca_certs='/ca.crt', cert_reqs=ssl.CERT_REQUIRED, tls_version=ssl.PROTOCOL_TLS_CLIENT)
    client.on_connect = on_connect
    client.on_message = on_message
    client.reconnect_delay_set(2, 60)
    while True:
        try:
            client.connect('mosquitto', 8883, keepalive=30)
            break
        except OSError as error:
            log(f'Broker not reachable yet ({error}); retrying.')
            time.sleep(3)
    client.loop_forever(retry_first_connection=True)


if __name__ == '__main__':
    main()
