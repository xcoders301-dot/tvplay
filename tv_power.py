#!/usr/bin/env python3
"""Nyalakan / matikan TV Samsung (UA55U8000FKXXD) dari STB.

Pakai:
  tv_power.py <host> <on|off> [token_ws]

- Status power dibaca dari REST http://<host>:8001/api/v2/ (field PowerState).
  Firmware ini mengembalikan "" saat standby, "on" saat menyala.
- Perintah kirim tombol KEY_POWER lewat WebSocket remote wss://<host>:8002
  (KEY_POWERON tidak bekerja pada firmware ini; WoL/WLAN juga tidak).
- Idempoten: kalau sudah di state target, tidak mengirim apa-apa.
"""
import base64
import json
import ssl
import sys
import time
import urllib.request

import websocket


def load_token():
    cfg = {}
    try:
        with open('/root/tv/config.env') as f:
            for line in f:
                line = line.strip()
                if line and not line.startswith('#') and '=' in line:
                    k, v = line.split('=', 1)
                    cfg[k.strip()] = v.strip().strip('"').strip("'")
    except OSError:
        pass
    if cfg.get('TV_TOKEN'):
        return cfg['TV_TOKEN']
    try:
        with open('/root/opencode/samsung_tv_token.json') as f:
            return json.load(f).get('token', '')
    except (OSError, ValueError):
        return ''


def power_state(host):
    try:
        with urllib.request.urlopen('http://%s:8001/api/v2/' % host, timeout=3) as r:
            ps = json.loads(r.read().decode()).get('device', {}).get('PowerState', '')
        return 'on' if str(ps).lower() == 'on' else 'off'
    except Exception:
        return None


def send_key_power(host, token):
    name = base64.b64encode(b'STB-arm64').decode()
    url = ('wss://%s:8002/api/v2/channels/samsung.remote.control'
           '?name=%s&token=%s&kus=1' % (host, name, token))
    ws = websocket.create_connection(
        url, timeout=6, sslopt={'cert_reqs': ssl.CERT_NONE, 'check_hostname': False})
    try:
        ws.settimeout(2)
        try:
            ws.recv()  # ms.channel.connect
        except Exception:
            pass
        ws.send(json.dumps({'method': 'ms.remote.control', 'params': {
            'Cmd': 'Click', 'DataOfCmd': 'KEY_POWER', 'Option': 'false',
            'TypeOfRemote': 'SendRemoteKey'}}))
        time.sleep(0.4)
    finally:
        ws.close()


def main():
    if len(sys.argv) < 3 or sys.argv[2] not in ('on', 'off'):
        print('usage: tv_power.py <host> <on|off> [token]', file=sys.stderr)
        return 2
    host, target = sys.argv[1], sys.argv[2]
    token = sys.argv[3] if len(sys.argv) > 3 else load_token()
    cur = power_state(host)
    if cur is None:
        print('error: TV %s tidak merespons di port 8001' % host, file=sys.stderr)
        return 1
    if cur == target:
        print('power=%s ok (sudah %s)' % (target, target))
        return 0
    if not token:
        print('error: token WS tidak ditemukan (TV_TOKEN di /root/tv/config.env)', file=sys.stderr)
        return 1
    try:
        send_key_power(host, token)
    except Exception as e:
        print('warning: kirim KEY_POWER gagal: %s' % e, file=sys.stderr)
    for _ in range(30):
        time.sleep(0.5)
        if power_state(host) == target:
            print('power=%s ok' % target)
            return 0
    now = power_state(host)
    print('error: state power tidak berubah ke %s (sekarang %s)' % (target, now), file=sys.stderr)
    return 1


if __name__ == '__main__':
    sys.exit(main())
