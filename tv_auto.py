#!/usr/bin/env python3
"""Pra-eksekusi tvplay: auto-sync IP TV + auto minta token bila REST 401.

Token baru disimpan oleh tv_pair.py ke samsung_tv_token.json & config.env,
lalu perintah tvplay asli dilanjutkan (tanpa perlu campur tangan lagi).
"""
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request

sys.path.insert(0, '/root/tv/scripts')
import tvconfig

BIN = '/usr/local/bin/tvplay.bin'
TOKEN_FILE = '/root/opencode/samsung_tv_token.json'
LAST_PAIR = '/root/tv/data/last_pair_attempt'
COOLDOWN = 600  # detik; hindari prompt tiap panggil saat user belum sempat approve
PAIR_WAIT = int(os.environ.get('TV_PAIR_WAIT', '120'))
NEED_TOKEN = {'play', 'ensure', 'front', 'resume', 'on', 'off', 'next', 'watch', 'prev'}


def load_token():
    try:
        with open(TOKEN_FILE) as f:
            return json.load(f).get('token') or ''
    except (OSError, ValueError):
        return ''


def tv_alive(host):
    try:
        urllib.request.urlopen('http://%s:8001/api/v2/' % host, timeout=1.5).read(128)
        return True
    except Exception:
        return False


def token_ok(host, tok):
    if not tok:
        return False
    req = urllib.request.Request(
        'http://%s:8001/api/v2/applications' % host,
        headers={'Authorization': 'Bearer ' + tok})
    try:
        urllib.request.urlopen(req, timeout=1.5).read(128)
        return True
    except urllib.error.HTTPError as e:
        return e.code != 401  # 401 = token ditolak; kode lain berarti auth diterima
    except Exception:
        return False


def main():
    args = sys.argv[1:]
    # sinkron IP (env > config.env > ARP > discovery REST lintas subnet)
    host = tvconfig.host(sync=True)

    cmd = next((a.lstrip('-') for a in args if not a.startswith('-')), '')
    if cmd in NEED_TOKEN and tv_alive(host) and not token_ok(host, load_token()):
        forced = os.environ.get('TVPLAY_PAIR') == '1'
        last = 0.0
        try:
            last = float(open(LAST_PAIR).read().strip())
        except (OSError, ValueError):
            pass
        if forced or time.time() - last > COOLDOWN:
            with open(LAST_PAIR, 'w') as f:
                f.write(str(time.time()))
            print('[tvplay] token REST tidak valid -> minta pairing (Allow di TV)...', flush=True)
            env = os.environ.copy()
            env['TV_PAIR_WAIT'] = str(PAIR_WAIT)
            subprocess.call([sys.executable, '/root/tv/scripts/tv_pair.py', host], env=env)

    os.execv(BIN, [BIN] + args)


if __name__ == '__main__':
    main()
