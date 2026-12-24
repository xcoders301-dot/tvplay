"""Resolver IP TV Samsung dari STB — tanpa IP hardcode di skrip.

Prioritas: env TV_HOST > config.env yang masih menjawab > ARP by MAC >
discovery REST lintas subnet (verifikasi model/name TV) + auto-sync config.env.
MAC perangkat tetap 04:CB:01:E7:7E:5A; IP DHCP bisa berubah, termasuk pindah subnet.
"""
import concurrent.futures
import json
import os
import re
import socket
import subprocess
import sys
import urllib.request

TV_MAC = '04:cb:01:e7:7e:5a'
TV_MODEL = 'UA55U8000FKXXD'
CFG = '/root/tv/config.env'


def config():
    cfg = {}
    try:
        with open(CFG) as f:
            for line in f:
                line = line.strip()
                if line and not line.startswith('#') and '=' in line:
                    k, v = line.split('=', 1)
                    cfg[k.strip()] = v.strip().strip('"').strip("'")
    except OSError:
        pass
    return cfg


def discover_arp():
    try:
        with open('/proc/net/arp') as f:
            next(f, None)
            for line in f:
                p = line.split()
                if len(p) >= 4 and p[3].lower() == TV_MAC:
                    return p[0]
    except OSError:
        pass
    return None


def is_tv(ip, timeout=0.25):
    """Cek REST /api/v2/ (tidak butuh token) dan verifikasi identitas TV."""
    try:
        with urllib.request.urlopen('http://%s:8001/api/v2/' % ip, timeout=timeout) as r:
            dev = json.loads(r.read().decode('utf-8', 'replace')).get('device', {})
        if dev.get('modelName') == TV_MODEL or 'Crystal UHD' in str(dev.get('name', '')):
            return True
    except Exception:
        pass
    return False


def candidate_ips():
    """IP kandidat: config/ARP/local subnet + prefix historis & umum."""
    preferred = []
    for ip in (os.environ.get('TV_HOST'), config().get('TV_HOST'), discover_arp()):
        if ip and ip not in preferred:
            preferred.append(ip)

    prefixes = set()
    try:
        out = subprocess.check_output(['ip', '-4', 'addr'], timeout=2).decode()
        for m in re.finditer(r'inet (\d+\.\d+\.\d+)\.\d+/\d+', out):
            prefixes.add(m.group(1))
    except Exception:
        pass
    try:
        out = subprocess.check_output(['ip', '-4', 'route'], timeout=2).decode()
        for m in re.finditer(r'(?:default via |)(\d+\.\d+\.\d+)\.\d+', out):
            prefixes.add(m.group(1))
    except Exception:
        pass
    for path in (CFG, '/root/tv/README.md'):
        try:
            with open(path) as f:
                for m in re.finditer(r'192\.168\.(\d+)\.', f.read()):
                    prefixes.add('192.168.' + m.group(1))
        except OSError:
            pass
    prefixes.update('192.168.%d' % p for p in (1, 4, 50, 52, 110))

    seen = set(preferred)
    for pref in sorted(prefixes):
        for last in range(1, 255):
            ip = '%s.%d' % (pref, last)
            if ip not in seen:
                seen.add(ip)
                preferred.append(ip)
    return preferred


def discover_network():
    """Scan paralel port 8001 lalu verifikasi REST; kembalikan IP TV atau None."""
    ips = candidate_ips()
    with concurrent.futures.ThreadPoolExecutor(max_workers=256) as ex:
        for ip in ex.map(lambda x: (x, is_tv(x)), ips):
            if ip[1]:
                return ip[0]
    return None


def sync_config(ip):
    cfg = {}
    try:
        with open(CFG) as f:
            lines = f.readlines()
    except OSError:
        return False
    out = []
    changed = False
    for line in lines:
        if line.startswith('TV_HOST='):
            if line.strip() != 'TV_HOST=%s' % ip:
                line = 'TV_HOST=%s\n' % ip
                changed = True
        out.append(line)
    if not changed:
        return False
    tmp = CFG + '.tmp'
    with open(tmp, 'w') as f:
        f.writelines(out)
    os.replace(tmp, CFG)
    return True


def host(sync=False):
    env = os.environ.get('TV_HOST')
    if env:
        return env
    cfg_host = config().get('TV_HOST')
    if cfg_host and is_tv(cfg_host):
        return cfg_host
    arp = discover_arp()
    if arp and is_tv(arp):
        if sync:
            sync_config(arp)
        return arp
    ip = discover_network()
    if ip:
        if sync:
            sync_config(ip)
        return ip
    if cfg_host:
        return cfg_host
    sys.exit('error: IP TV tidak ditemukan — set TV_HOST atau jalankan /root/tv/scripts/discover.sh')


if __name__ == '__main__':
    do_sync = '--sync' in sys.argv
    found = host(sync=do_sync)
    print(found)
