# Setup and operational runbook

Run commands from the repository root. `main` contains the final integrated build.

## Prerequisites

- Git and repository read access if private.
- Docker Desktop with the Compose plugin running.
- Python 3 and OpenSSL with `req -addext` support.
- PlatformIO CLI (`pio`) for firmware builds/uploads.
- XIAO ESP32S3 Sense with camera, wired MPU6500/button/LED, USB data cable,
  FAT32 microSD and a card reader. VLC is useful for AVI playback.
- A controlled 2.4 GHz network reachable by both laptop and device.

```sh
git clone https://github.com/Vishy003/CS244P-Recording-Glasses.git
cd CS244P-Recording-Glasses
git branch --show-current
python3 scripts/setup.py
docker compose ps
```

Setup generates local passwords, CA/broker certificates and scoped database tokens,
and starts services. It invokes Docker and OpenSSL. Its generated `.env`, `.local/`
and firmware secret headers must stay out of Git. Do not replace `.env` while
retaining an existing initialized database volume: its passwords may no longer match.

## Configure device access and build

```sh
python3 scripts/enable_private_lan.py <laptop-private-IP>
```

Select the actual private IPv4 address reachable by the device, not 127.0.0.1.
This script configures private-interface broker access and certificate settings.
Edit the ignored `.local/wifi.json` with the real values, for example:

```json
{"ssid":"YOUR_2_4_GHZ_SSID","password":"YOUR_WIFI_PASSWORD","mqtt_host":"YOUR_LAPTOP_PRIVATE_IP"}
```

These are placeholders, not working default credentials. Do not copy secrets into
issues, screenshots, commits or this document. The integrated firmware also supports
multiple networks and mDNS as described in the README. Start with an explicit IP.

```sh
python3 scripts/prepare_firmware.py --xiao
pio run -d firmware-xiao -e xiao_glasses
pio device list
pio run -d firmware-xiao -e xiao_glasses -t upload --upload-port <device-port>
pio device monitor --port <device-port> --baud 115200
```

Replace `<device-port>` with the actual port (for example a macOS USB modem path or
Windows COM port). Close any other serial monitor before upload. Upload overwrites
the installed firmware; preserve any existing build/media needed before doing so.

## Verify operation

- Inspect serial status for SD/IMU/MQTT state. Release button, press to record, then
  press again to stop. LED is visible during camera activity. No audio is recorded.
- In serial, `LS` lists card recordings when idle and `I2C` prints bus diagnostics.
- TLS needs a valid clock. Allow network time synchronization. For an isolated
  bench setup, send `TIME <current-UTC-Unix-epoch>` over serial. Do not invent time
  or bypass certificate validation to make a connection succeed.
- Open Grafana at http://localhost:3000/d/group18-vertical-slice and InfluxDB at
  http://localhost:8086. Both use username `admin`; their different generated
  passwords are in `.env`. Do not use the MQTT password hashes for browser login.
- Check http://localhost:8090/latest.jpg and `/latest.json` after a recording with
  a snapshot. The general dashboard at http://localhost:3000/d/group18-glasses
  contains the snapshot panel. Reload to see a newer preview.
- Confirm real `source=xiao_imu` records and matching recording IDs, not just green
  container status. Grafana queries InfluxDB. Video is on SD, not in InfluxDB.

Optional server smoke test:

```sh
python3 scripts/verify.py
```

It inserts labeled synthetic data through MQTT/TLS and deletes its test record.
Do not present it as a real-device run or retained soak-test evidence.

## Retrieve recordings and shut down

Stop recording, confirm successful shutdown, power off, then remove the card.
Copy recordings into private local storage. Check and play the files:

```sh
python3 scripts/check_recording.py <path-to-recordings-folder>
```

The checker validates structure but VLC playback is a separate check. Never remove
the card during a write. Stop services without deleting their volumes:

```sh
docker compose stop
```

Resume with `docker compose up -d`. Avoid `docker compose down -v`: it deletes
persistent database/dashboard volumes. Preserve evidence before cleanup.

## Incident response

| Symptom | Checks and response |
| --- | --- |
| Docker connection refused | Start Docker Desktop. Run `docker compose ps` and `docker compose up -d`. |
| Browser cannot connect | Check containers and localhost ports 3000/8086. Device presence is not required for login pages to open. |
| Stale/no telemetry | Inspect `docker compose logs --tail=100 mosquitto telegraf influxdb`. Confirm device clock, CA trust, Wi-Fi/private IP, credentials and real sensor reads. Never use an insecure TLS fallback. |
| Laptop changed network | Re-run `enable_private_lan.py` with the new reachable private IP. Check routing and firewall. Use configured mDNS/network settings where applicable. |
| IMU missing | Disconnect power before checking 3V3/GND and D4/D5. Run `I2C`. WHO_AM_I 0x70 is not an I2C address. |
| Recording refused | Check FAT32 card, free space and serial reason. Preserve existing media before changing storage. |
| Camera fault, LED stays on | Stop use and disconnect power. Inspect camera connections and diagnostics before restarting. |
| Snapshot missing | Record long enough for a snapshot, check MQTT state and `docker compose logs --tail=100 snapshots`. A prior preview may be stale. |
| Power interruption | Allow recovery at next boot. Copy and validate the AVI. Record failure if recovery did not produce a playable file. |

Log incident start/end in UTC, boot/recording IDs, evidence, cause and recovery.
Do not infer exact outage durations from counters. Delete private recordings and
snapshots after grading under the consent plan, after any authorized evidence
retention requirements are satisfied. Do not publish raw media or secrets.
