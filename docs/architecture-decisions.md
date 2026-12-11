# Architecture decision records

These records describe the integrated `xiao_glasses` implementation on `main`.
Source of truth: `firmware-xiao/src/glasses.cpp`, `compose.yaml`, and `config/`.

## ADR 1: Save video locally on microSD

**Decision:** Write camera JPEG frames into MJPEG AVI files under `/recordings/`.

**Reason:** Continuous video need not traverse Wi-Fi or depend on the laptop.
The device retains full recordings while publishing smaller telemetry messages and
one preview snapshot per sufficiently long recording.

**Trade-offs:** A working FAT32 card and free space are required. Writes consume
power and can fail. The firmware checks storage, flushes periodically, finalizes
AVI indexes, and attempts interrupted-file recovery on boot. These mechanisms
reduce risk but do not guarantee recovery after every storage or power failure.
Full video is retrieved using a card reader, not from InfluxDB.

## ADR 2: Separate recording from networking

**Decision:** The Arduino loop handles the button, LED, camera and SD writes on
core 1. A task pinned to core 0 handles IMU sampling and Wi-Fi/MQTT communication.

**Reason:** Slow connection attempts should not directly block the recording loop.

**Trade-offs:** Both tasks share board resources. Cross-task event queues and
snapshot ownership require coordination. The event queue is bounded and volatile.
Only a pending snapshot is retained, and motion samples do not have persistent
offline buffering. Network independence is not a real-time performance guarantee.

## ADR 3: MQTT over certificate-verified TLS

**Decision:** Use Mosquitto on port 8883 with client passwords, topic ACLs and
server certificate verification. OpenSSL creates a local CA and broker certificate.
The integrated firmware validates the fixed certificate name `group18-mqtt`.

**Reason:** MQTT fits compact telemetry and event messages. TLS protects transport
and authenticates the broker. ACLs restrict each account's topics.

**Trade-offs:** Setup requires certificate and secret handling, a valid device
clock, and network reachability. Certificate renewal is not automated. Firmware
publishes using QoS 0, so a successful publish call is not proof of database storage.
Credentials in firmware are not protected against physical flash extraction.

## ADR 4: Telegraf, InfluxDB, Grafana and Docker Compose

**Decision:** Telegraf parses MQTT JSON into the InfluxDB `telemetry` bucket.
Grafana uses Flux queries to display measurements. Compose starts the services.

**Reason:** Existing ingestion and visualization tools avoid a custom telemetry
backend and dashboard application. The stack runs on a local laptop.

**Trade-offs:** The laptop is a single point of failure. Service health does not
prove end-to-end delivery. Host storage and resource limits require monitoring.
Database/dashboard ports default to localhost. MQTT is exposed only on an
explicitly selected private interface for device access.

## ADR 5: Preview snapshots are separate from telemetry storage

**Decision:** A Python MQTT/TLS subscriber stores JPEG files in the ignored
`.local/snapshots/` directory and serves them on localhost port 8090.

**Reason:** Grafana can show a recent image without putting binary media in the
time-series database or uploading full video.

**Trade-offs:** This is a snapshot, not live video. A short recording may not
produce one. The latest snapshot can become stale. Local HTTP access has no
separate application login, and media retention requires operator action.

## ADR 6: Physical capture control and visible indicator

**Decision:** D2 uses an active-low button with 40 ms debounce and a stable-release
requirement. D1 drives the red LED before camera initialization. Successful stop
finalizes the file before switching the LED off. Camera faults keep the LED on.
The microphone is never initialized.

**Trade-offs:** The indicator depends on trusted firmware. Secure boot, flash
encryption and signed firmware enforcement are not enabled on the course kit.
