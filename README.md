# tvplay

Kendali YouTube di Samsung TV (Tizen) dari STB Armbian lewat CDP — tanpa Cast/DIAL
dan tanpa input UI buta. Bisa juga menyalakan/matikan TV dan mengatur volume.

## Persyaratan instalasi

**STB (arm64):**
- Binary `tvplay` statis aarch64 (`/usr/local/bin/tvplay`)
- `curl` dengan dukungan `--compressed` (pencarian judul + oEmbed)
- `python3` + modul `websocket` (`websocket-client`, untuk `tvplay on|off`)
- `/root/tv/scripts/tv_power.py` (helper on/off) dan `tvconfig.py` (resolver IP)
- `/root/tv/config.env` berisi `TV_HOST` dan `TV_TOKEN`; fallback token ada di
  `/root/opencode/samsung_tv_token.json`
- `/root/tv/data/` writable (cache port CDP, `search_cache`, `loop`, lock)
- Akses ke TV: port `8001` (REST), `8002` (WS remote), `9197` (volume UPnP),
  port CDP acak `30000–50000`; akses internet untuk pencarian YouTube

**TV:**
- Samsung Tizen dengan **TizenBrew** `xvvl3S1bvH.TizenBrewStandalone` + modul
  **TizenTube** aktif (app YouTube native tidak bisa dikendalikan)
- Satu LAN dengan STB, MAC `04:CB:01:E7:7E:5A`

IP TV **tidak di-hardcode**: `env TV_HOST` → `config.env` → ARP by MAC
(sama seperti `tvconfig.py`). Jalankan `/root/tv/scripts/discover.sh` bila IP DHCP berubah.

## Pasang

```bash
curl -fL -o /usr/local/bin/tvplay \
  https://github.com/xcoders301-dot/tvplay/releases/latest/download/tvplay
chmod 755 /usr/local/bin/tvplay

mkdir -p /root/tv/scripts
curl -fL -o /root/tv/scripts/tv_power.py \
  https://raw.githubusercontent.com/xcoders301-dot/tvplay/main/tv_power.py
curl -fL -o /root/tv/scripts/tvconfig.py \
  https://raw.githubusercontent.com/xcoders301-dot/tvplay/main/tvconfig.py

tvplay status
```

Build manual / CI: `aarch64-linux-gnu-gcc -O2 -Wall -Wextra -s -static -o tvplay tvplay.c`
atau jalankan workflow GitHub Actions `build-tvplay`.

## Pemakaian

```bash
tvplay play [-r] "<judul|videoId|url>"   # putar (-r = loop)
tvplay status | pause | resume | stop | next
tvplay seek <detik> | back [detik] | fwd [detik]
tvplay repeat [get|on|off]
tvplay vol [get|0-100|+N|-N] | mute [...]         # UPnP, tanpa CDP
tvplay on | off                          # power standby (idempoten, tanpa CDP)
tvplay ensure | front | port
```

Tambahan: `-q` / `--quiet` menyembunyikan log `[tvplay]`.

## Perilaku

- `play` memanggil `window._yttv.Gn.loadVideoById()` di webview (tanpa ketik/klik UI);
  sukses bila `vid` cocok, `t` maju, `paused=false`, `dur > 60`, `hash` berisi `watch`.
- `on`/`off` baca `PowerState` REST lalu kirim `KEY_POWER` lewat WS `:8002`;
  tidak mengirim tombol bila sudah di state target (`KEY_POWERON`/WoL tidak bekerja).
- Auto-ensure bila port CDP mati, kecuali perintah baca-saja (`status`, `port`, `vol`, `mute`).
- Tanpa daemon/watcher; untuk loop pakai `play -r`.

Lihat [`CHANGELOG.md`](CHANGELOG.md) untuk riwayat versi.
