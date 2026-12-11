# Test plan

## Scope and evidence

Target: `xiao_glasses` in `firmware-xiao/src/glasses.cpp`. These are repeatable
procedures and expected results, not a claim that all cases below were executed.
For each run record the Git commit, firmware environment, UTC start/end, supply,
network, publication interval and equipment. Save timestamped serial/container logs
and database exports privately. Never commit credentials or captured media.

Historical component checks documented in the README include 20/20 camera frames
and a 299-frame RAM-capture session. They do not validate final saved-video recovery
or a complete 72-hour integrated run. The final report's dashboard summaries are
separate evidence; raw timing and power measurements must not be inferred from them.

## Preconditions

Follow [the runbook](runbook.md), use the actual wiring in the README, and test only
with consenting participants in the approved private setting. Prepare a FAT32 card.
Close competing serial monitors. Do not burn eFuses or enable secure boot/flash
encryption on the reused course kit.

| ID | Procedure | Expected outcome and evidence |
| --- | --- | --- |
| T01 | Boot normally, then boot with button held. Release before pressing again. | Camera/LED initially off. A held-at-boot button does not start recording. Retain serial log and visual LED observation. |
| T02 | Press once to start, wait several seconds, press again to stop. | LED on before camera initialization. File saved under `/recordings/`. LED off after successful shutdown/finalization. Record start/stop events. |
| T03 | Try normal short presses and a long hold. | A stable press produces one transition rather than repeated toggles. Debounce is 40 ms, not a post-recording LED delay. |
| T04 | Copy an AVI after stopping and powering off. Run `python3 scripts/check_recording.py <file.avi>` and play it in VLC. | Checker reports valid structure and frames. Visually verify playback and absence of audio. Structural checks alone do not prove decoder playback. |
| T05 | Power off, remove card, restart and request recording. Use a spare card for capacity testing. | Recording refused without usable storage. Do not fill or damage the only evidence card. Check refusal diagnostics. |
| T06 | Keep IMU stationary, then rotate it. | Correct sensor identity and plausible gravity/angular readings. Distinguish WHO_AM_I 0x70 from I2C address 0x68/0x69. |
| T07 | Observe telemetry while recording. | Fresh `source=xiao_imu` records and recording events reach InfluxDB/Grafana. Match recording and boot IDs. Successful MQTT publish alone is insufficient evidence. |
| T08 | Record for more than approximately half a second. | Snapshot service receives a JPEG. Check `/latest.json`, `/latest.jpg` and Grafana. Match recording ID. Full video stays on SD. |
| T09 | Temporarily interrupt the controlled network while recording. | Local recording can continue, network retries occur, and telemetry resumes after restoration. Measure actual outage and lost data. Do not claim complete backlog replay. |
| T10 | With power off disconnect IMU, then boot. Power off before reconnecting. | Camera control remains separately testable. Missing sensor is reported and rediscovery works after restoration. This does not simulate every transient electrical fault. |
| T11 | Use a disposable test recording/card to interrupt power mid-recording, then reboot. | Recovery is attempted. Validate the resulting file and log complete frames retained. Recovery can fail; record the actual outcome. |
| T12 | Run `python3 scripts/verify.py` on the local test stack. | Checks authenticated TLS ingestion, anonymous rejection, topic restrictions and Grafana query. Uses labeled synthetic telemetry and deletes its test record. This is not a hardware or soak test. |

## Reliability and power protocol

Run the integrated device for at least 72 consecutive hours on a controlled
network with reliable power. Record the observation window independently of
uptime since boot. Export events and motion samples, partition sequence accounting
by boot ID, and distinguish sampling gaps from received sequence gaps. The current
firmware increments sequence after successful publish, so sequence gaps alone
understate some offline loss. Keep expected publication counts, unique received
counts, duplicate counts, outage start/end times and supported causes.

Measure current at a stated supply point with an appropriate meter during idle,
telemetry and recording. Record battery capacity, voltage, duty cycle and sampling
method. Compare like-for-like measured averages with the Progress Report budget.
Battery runtime alone is not a current measurement. No results or timestamps should
be filled in without retained observations.
