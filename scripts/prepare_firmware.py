#!/usr/bin/env python3
"""Generate an ignored C++ config from private local input; never print secrets.

.local/wifi.json may list several networks; the firmware joins whichever is in range:
  {"networks": [{"ssid": "...", "password": "...", "mqtt_host": "192.168.0.18"},
                {"ssid": "...", "password": "...", "mqtt_host": ""}],
   "server_mdns_name": "ENVY"}
An empty mqtt_host means "find the laptop by its mDNS name on that network".
The older single-network form {"ssid", "password", "mqtt_host"} still works.
"""
import json
import sys
from setup import ROOT, load_env

CERT_NAME = 'group18-mqtt'  # fixed DNS name in the broker certificate, independent of IP


def c_string(value):
    return json.dumps(value)


path = ROOT / '.local' / 'wifi.json'
if not path.exists():
    path.write_text(json.dumps({'ssid': '', 'password': '', 'mqtt_host': ''}, indent=2)+'\n')
    path.chmod(0o600)
wifi = json.loads(path.read_text())
env = load_env()
if not wifi.get('mqtt_host'):
    address = env.get('MQTT_BIND_ADDRESS', '')
    if address and address != '127.0.0.1':
        wifi['mqtt_host'] = address
        path.write_text(json.dumps(wifi, indent=2)+'\n')
        path.chmod(0o600)
networks = wifi.get('networks') or [{k: wifi.get(k, '') for k in ('ssid', 'password', 'mqtt_host')}]
mdns_name = wifi.get('server_mdns_name', '')
for n in networks:
    if not (n.get('ssid') and n.get('password')):
        raise SystemExit('Every network needs an SSID and password. No header generated.')
    if not (n.get('mqtt_host') or mdns_name):
        raise SystemExit('Each network needs an mqtt_host, or set server_mdns_name. No header generated.')
ca = (ROOT / '.local' / 'mosquitto' / 'ca.crt').read_text()
project = 'firmware-xiao' if '--xiao' in sys.argv[1:] else 'firmware'
first = networks[0]
lines = ['#pragma once']
# Single-network names kept for the older firmware variants (first network).
for key, value in [('WIFI_SSID', first['ssid']), ('WIFI_PASSWORD', first['password']),
                   ('MQTT_HOST', first.get('mqtt_host') or wifi.get('mqtt_host', '')),
                   ('MQTT_PASSWORD', env['MQTT_DEVICE_PASSWORD']), ('MQTT_CA', ca),
                   ('MQTT_SERVER_MDNS_NAME', mdns_name), ('MQTT_CERT_NAME', CERT_NAME)]:
    lines.append('static const char '+key+'[] = '+c_string(value)+';')
lines.append('static const int WIFI_COUNT = %d;' % len(networks))
for array, key in [('WIFI_SSIDS', 'ssid'), ('WIFI_PASSWORDS', 'password'), ('MQTT_HOSTS', 'mqtt_host')]:
    lines.append('static const char* const '+array+'[] = {' +
                 ', '.join(c_string(n.get(key, '')) for n in networks) + '};')
output = ROOT / project / 'include' / 'device_secrets.h'
output.write_text('\n'.join(lines)+'\n')
output.chmod(0o600)
print(f'Private firmware config generated for {len(networks)} network(s); passwords not printed.')
print('Wi-Fi credentials stay in .local/wifi.json and the ignored header; never commit either.')
