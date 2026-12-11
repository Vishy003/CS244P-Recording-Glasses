# Bill of materials

One assembled prototype. Laptop/server equipment is shared infrastructure rather
than a component mounted on each pair of glasses.

| Component | Quantity | Purpose / specification |
| --- | --- | --- |
| Seeed XIAO ESP32S3 | 1 | Microcontroller, Wi-Fi and integrated firmware |
| Sense expansion board and camera | 1 | Camera and microSD interface; avoid double-counting if bought as one XIAO Sense bundle |
| MPU6500 breakout | 1 | Acceleration and angular velocity; module identified by WHO_AM_I 0x70 despite earlier MPU6050 labeling |
| microSD card | 1 | FAT32 storage for MJPEG AVI files; proposal listed an existing 32 GB card |
| Momentary button | 1 | D2 to GND with firmware pull-up |
| Red LED | 1 | D1 activity indicator |
| 330 ohm resistor | 1 | Series LED current limiting |
| Glasses frame and mounting materials | 1 set | Wearable mounting and strain relief |
| Prototype board, wires and connectors | 1 set | Electrical assembly |
| 3.7 V battery | 1 optional | Portable power; confirm actual capacity and chemistry from its label |
| USB data/power cable | 1 | Programming, serial diagnostics and USB power |
| Laptop with Docker | 1 shared | Broker, ingestion, database, dashboard and snapshot service |
| microSD reader | 1 shared | Copy saved AVI files for validation/playback |

## Cost basis

The proposal estimated additional purchases as follows. These are historical
planning estimates, not receipts or volume supplier quotes.

| Item | Proposal estimate (USD) |
| --- | --- |
| XIAO ESP32S3 Sense with camera expansion | Approximately $14 |
| Compatible battery | $10-15 |
| Wire, connectors and mounting materials | $5-10 |
| Additional purchases subtotal | $29-39 before tax/shipping |

The existing card and frame were listed as already available. Kit parts were
reused. Zero additional purchase cost is not zero replacement or production cost.
The proposal's battery capacity assumption is not a verified final specification.
Battery voltage and reported runtime do not establish measured current draw.

## Production costing

No validated 100-unit or 1,000-unit quotation is supplied. Obtain dated quotes for
all per-device parts, enclosure, assembly, test, yield allowance and shipping before
claiming a volume unit cost. Record supplier, part number, quantity break, currency,
quote date and inclusions. List shared hosting, maintenance and replacement-media
costs separately. Do not apply an unsupported bulk-discount percentage to the
prototype subtotal or describe a planning estimate as a measured purchase cost.
