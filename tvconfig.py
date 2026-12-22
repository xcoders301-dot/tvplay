"""Resolver IP TV Samsung dari STB — tanpa IP hardcode di skrip.

Prioritas: env TV_HOST > /root/tv/config.env > ARP (/proc/net/arp) by MAC.
MAC perangkat tetap 04:CB:01:E7:7E:5A; IP DHCP bisa berubah.
"""
import os
import sys

TV_MAC = '04:cb:01:e7:7e:5a'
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


def host():
    env = os.environ.get('TV_HOST')
    if env:
        return env
    ip = config().get('TV_HOST') or discover_arp()
    if not ip:
        sys.exit('error: IP TV tidak ditemukan — set TV_HOST atau jalankan /root/tv/scripts/discover.sh')
    return ip


if __name__ == '__main__':
    print(host())
