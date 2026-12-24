# tvplay

Kendali YouTube di Samsung TV (Tizen) dari STB Armbian lewat CDP — tanpa Cast/DIAL
dan tanpa input UI buta. Bisa juga menyalakan/matikan TV dan mengatur volume.

## Persyaratan instalasi

**STB (arm64):**
- Binary `tvplay` statis aarch64 (`/usr/local/bin/tvplay`)
- `curl` dengan dukungan `--compressed` (pencarian judul + oEmbed)
- `python3` + modul `websocket` (`websocket-client`, untuk `tvplay on|off`)
- Binary `tvplay` statis aarch64 (`/usr/local/bin/tvplay.bin`) + wrapper
  `/usr/local/bin/tvplay` (`tvplay-wrapper`)
- `curl` dengan dukungan `--compressed` (pencarian judul + oEmbed)
- `python3` + modul `websocket` (`websocket-client`, untuk `tvplay on|off` & pairing)
- `/root/tv/scripts/`: `tv_power.py` (on/off), `tvconfig.py` (resolver + auto-sync IP),
  `tv_pair.py` (pairing token), `tv_auto.py` (pra-eksekusi auto IP & token)
- `/root/tv/config.env` berisi `TV_HOST` dan `TV_TOKEN` (keduanya auto-diperbarui);
  fallback token ada di `/root/opencode/samsung_tv_token.json`
- `/root/tv/data/` writable (cache port CDP, `search_cache`, `loop`, lock, cooldown pairing)
- Akses ke TV: port `8001` (REST), `8002` (WS remote), `9197` (volume UPnP),
  port CDP acak `30000–50000`; akses internet untuk pencarian YouTube

**TV:**
- Samsung Tizen dengan **TizenBrew** `xvvl3S1bvH.TizenBrewStandalone` + modul
  **TizenTube** aktif (app YouTube native tidak bisa dikendalikan)
- MAC `04:CB:01:E7:7E:5A`; TV boleh berada di subnet lain asal terjangkau dari STB

IP TV **tidak di-hardcode**: `env TV_HOST` → `config.env` yang masih menjawab →
ARP by MAC → discovery REST `/api/v2/` lintas subnet (verifikasi model
`UA55U8000FKXXD`), lalu auto-sync `TV_HOST` di `config.env`.

## Pasang (dengan wrapper auto)

```bash
curl -fL -o /usr/local/bin/tvplay.bin \
  https://github.com/xcoders301-dot/tvplay/releases/latest/download/tvplay
chmod 755 /usr/local/bin/tvplay.bin
curl -fL -o /usr/local/bin/tvplay \
  https://raw.githubusercontent.com/xcoders301-dot/tvplay/main/tvplay-wrapper
chmod 755 /usr/local/bin/tvplay

mkdir -p /root/tv/scripts
for f in tv_power.py tvconfig.py tv_pair.py tv_auto.py; do
  curl -fL -o "/root/tv/scripts/$f" \
    "https://raw.githubusercontent.com/xcoders301-dot/tvplay/main/$f"
done

tvplay status
```

Tanpa wrapper, binary saja tetap bisa dipanggil langsung sebagai `/usr/local/bin/tvplay.bin`.
Build manual / CI: `aarch64-linux-gnu-gcc -O2 -Wall -Wextra -s -static -o tvplay tvplay.c`
atau jalankan workflow GitHub Actions `build-tvplay`.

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
- **Auto IP & auto token (via wrapper):** setiap pemanggilan sinkron IP TV;
  bila token REST ditolak (401, mis. setelah TV reset/duid berubah), wrapper
  otomatis menjalankan `tv_pair.py` dan menunggu persetujuan **Allow / Izinkan**
  di TV (default `TV_PAIR_WAIT=120` detik), lalu menyimpan token baru ke
  `samsung_tv_token.json` + `config.env` dan melanjutkan perintah.
  Cooldown 10 menit berlaku agar tidak memunculkan prompt tiap panggil;
  paksa dengan `TVPLAY_PAIR=1 tvplay play ...`.
- Tanpa daemon/watcher; untuk loop pakai `play -r`.

Lihat [`CHANGELOG.md`](CHANGELOG.md) untuk riwayat versi.
