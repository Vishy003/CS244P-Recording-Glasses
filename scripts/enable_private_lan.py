#!/usr/bin/env python3
"""Bind only MQTT to this laptop's private LAN IP and issue a matching certificate.

Usage: python scripts/enable_private_lan.py [laptop-private-IP]
Without an IP, the laptop's current Wi-Fi address is detected. Rerun after switching
networks (for example home Wi-Fi <-> phone hotspot); the glasses need no reflash.
"""
import ipaddress
import json
import os
import socket
import subprocess
import sys
from setup import ROOT, load_env, save_env, run

CERT_NAME = 'group18-mqtt'  # fixed name the firmware verifies, whatever the IP


def current_lan_address():
    # No packet is sent: connecting a UDP socket only selects the outgoing interface.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect(('192.0.2.1', 9))
        return s.getsockname()[0]


address = str(ipaddress.ip_address(sys.argv[1] if len(sys.argv) > 1 else current_lan_address()))
parsed = ipaddress.ip_address(address)
if not parsed.is_private or parsed.is_loopback or parsed.is_unspecified or parsed.is_link_local:
    raise SystemExit('Provide a specific private LAN address, not a wildcard/public/loopback address.')
os.chdir(ROOT)
ca = ROOT/'.local/ca'
broker = ROOT/'.local/mosquitto'
# Arduino's bundled mbedTLS 2.28 checks DNS SANs, not binary IP SANs.
# Keep the normal IP SAN as well, for strict desktop TLS clients.
(ca/'server.ext').write_text('subjectAltName=DNS:localhost,DNS:mosquitto,DNS:'+CERT_NAME+',DNS:'+address+
                            ',IP:127.0.0.1,IP:'+address+'\n'
                            'extendedKeyUsage=serverAuth\nbasicConstraints=CA:FALSE\n')
subprocess.run(['openssl','x509','-req','-in',str(ca/'server.csr'),'-CA',str(broker/'ca.crt'),
    '-CAkey',str(ca/'ca.key'),'-CAcreateserial','-out',str(broker/'server.crt'),'-days','365',
    '-extfile',str(ca/'server.ext')],check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
env=load_env()
env['MQTT_BIND_ADDRESS']=address
save_env(env)
path=ROOT/'.local/wifi.json'
wifi=json.loads(path.read_text()) if path.exists() else {'ssid': '', 'password': ''}
wifi['mqtt_host']=address
path.write_text(json.dumps(wifi,indent=2)+'\n')
path.chmod(0o600)
run('docker','compose','up','-d','--force-recreate','mosquitto')
print('MQTT TLS enabled on '+address+':8883. Database and dashboard remain localhost-only.')
