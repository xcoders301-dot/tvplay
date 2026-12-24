#!/usr/bin/env python3
"""Pair with Samsung Tizen TV via websocket (popup Allow/Izinkan di TV).

Pakai:
  tv_pair.py [IP]              # auto-detect IP bila tidak disebut
  TV_PAIR_WAIT=90 tv_pair.py   # lama menunggu persetujuan (default 90 detik)

Saat berhasil, token baru disimpan ke /root/opencode/samsung_tv_token.json
DAN TV_TOKEN di /root/tv/config.env.
"""
import base64
import json
import os
import ssl
import sys
import time

import websocket

from tvconfig import CFG, host as _tv_host

IP = sys.argv[1] if len(sys.argv) > 1 else _tv_host()
WAIT = int(os.environ.get('TV_PAIR_WAIT', '90'))
TOKEN_FILE = '/root/opencode/samsung_tv_token.json'
name = base64.b64encode(b'STB-arm64').decode()


def load_token():
    try:
        with open(TOKEN_FILE) as f:
            return json.load(f).get('token') or ''
    except (OSError, ValueError):
        return ''


def save_token(ip, tok):
    with open(TOKEN_FILE, 'w') as f:
        json.dump({'ip': ip, 'token': tok, 'saved': time.ctime()}, f)
    try:
        with open(CFG) as f:
            lines = f.readlines()
        out, found = [], False
        for line in lines:
            if line.startswith('TV_TOKEN='):
                out.append('TV_TOKEN=%s\n' % tok)
                found = True
            else:
                out.append(line)
        if not found:
            out.append('TV_TOKEN=%s\n' % tok)
        tmp = CFG + '.tmp'
        with open(tmp, 'w') as f:
            f.writelines(out)
        os.replace(tmp, CFG)
    except OSError:
        pass


old = load_token()
# Utamakan pairing tanpa token (memunculkan popup Allow di TV), baru coba token lama.
urls = [
    'wss://%s:8002/api/v2/channels/samsung.remote.control?name=%s&kus=1' % (IP, name),
    'ws://%s:8001/api/v2/channels/samsung.remote.control?name=%s' % (IP, name),
]
if old:
    urls += [
        'wss://%s:8002/api/v2/channels/samsung.remote.control?name=%s&token=%s&kus=1' % (IP, name, old),
        'ws://%s:8001/api/v2/channels/samsung.remote.control?name=%s&token=%s' % (IP, name, old),
    ]

print('Minta izin di TV: tekan "Allow / Izinkan" saat popup remote muncul (maks %ds)...' % WAIT, flush=True)
deadline = time.time() + WAIT
i = 0
while time.time() < deadline:
    url = urls[i % len(urls)]
    i += 1
    try:
        ws = websocket.create_connection(
            url, timeout=5, sslopt={'cert_reqs': ssl.CERT_NONE, 'check_hostname': False})
    except Exception as e:
        print('connect gagal (%s): %r' % (url.split('?')[0], e), flush=True)
        continue
    ws.settimeout(2)
    try:
        while time.time() < deadline:
            try:
                msg = ws.recv()
            except websocket.WebSocketTimeoutException:
                continue
            except Exception as e:
                print('recv: %r' % (e,), flush=True)
                break
            if not msg:
                continue
            try:
                data = json.loads(msg)
            except ValueError:
                continue
            ev = data.get('event')
            if ev == 'ms.channel.connect':
                tok = (data.get('data') or {}).get('token')
                if tok:
                    save_token(IP, tok)
                    print('TOKEN SAVED (%s) -> PAIRED' % IP, flush=True)
                    ws.close()
                    sys.exit(0)
                print('PAIRED (tanpa token baru)', flush=True)
                ws.close()
                sys.exit(0)
            if ev == 'ms.channel.unauthorized':
                print('ditolak di TV / token lama invalid, coba lagi...', flush=True)
            elif ev == 'ms.channel.timeOut':
                pass  # tunggu popup Allow, reconnect pada iterasi berikutnya
    finally:
        try:
            ws.close()
        except Exception:
            pass

print('NO CONNECT EVENT (tidak ada persetujuan dalam %ds)' % WAIT, flush=True)
sys.exit(1)
