# tvplay

Remote control untuk memutar video YouTube di **Samsung TV (Tizen)** lewat
TizenBrew + modul TizenTube, tanpa Cast/DIAL/YouTube Lounge dan tanpa input UI
buta.

`tvplay` bicara langsung ke webview YouTube lewat **Chrome DevTools Protocol
(CDP)** dan memakai API internal player `window._yttv.Gn.loadVideoById()`.
Satu-satunya klik UI adalah kartu *playback-preview* di beranda (dipakai untuk
navigasi internal ke halaman watch tanpa reload halaman).

## Pasang cepat (tanpa build)

```bash
curl -fL -o /usr/local/bin/tvplay \
  https://github.com/xcoders301-dot/tvplay/releases/latest/download/tvplay
chmod 755 /usr/local/bin/tvplay
tvplay status
```

## Build

Binary statis aarch64, di-build di GitHub Actions (`.github/workflows/build.yml`):

```bash
gh workflow run build-tvplay --ref main
gh run list --limit 1
gh run download <run-id> -n tvplay-aarch64 -D /tmp/tvplay-dl
install -m 755 /tmp/tvplay-dl/tvplay /usr/local/bin/tvplay
```

Manual (butuh cross-compiler):

```bash
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -s -static -o tvplay tvplay.c
```

## Pemakaian

```bash
tvplay play [-r|--repeat] "<judul|videoId|url>"   # default
tvplay ensure            # perbaiki setelah TV di-minimize / app disembunyikan
tvplay wake | front      # bangunkan app (front = kill+launch+restore posisi)
tvplay status            # vid, t, dur, paused, loop, vis, rs, hash, wt, muted
tvplay pause | resume | stop
tvplay seek <detik> | back <detik> | fwd <detik>
tvplay repeat on|off | repeat
tvplay port
tvplay vol [get|0-100]        # UPnP, tidak butuh CDP
tvplay mute [get|0|1|on|off]  # UPnP, tidak butuh CDP
tvplay on | off               # nyalakan/matikan TV dari standby (idempoten)
```

Contoh:

```bash
tvplay play -r "cuma kamu versi reggae"
tvplay play dQw4w9WgXcQ
tvplay play "https://www.youtube.com/watch?v=dQw4w9WgXcQ"
tvplay off && sleep 5 && tvplay on
```

Status exit `0` bila berhasil; output ringkas `OK=true vid=... t=... dur=...
paused=false loop=true`.

## Perilaku penting

- **Tanpa reload saat app sudah hidup.** Video dipanggil di beranda, YouTube
  memutarnya di kartu playback-preview, lalu kartu itu diklik lewat input CDP
  (trusted) → aplikasi melakukan navigasi internal ke
  `#/watch?v=<id>&list=RD<id>`. Tidak ada splash logo YouTube dan layer video
  langsung terpasang (tidak ada fase layar hitam).
- **Reload hanya fallback** bila kartu preview tidak muncul. Reload halaman
  YouTube (bukan restart app) memunculkan splash dan kadang layar hitam +
  audio; `play`/`ensure` lalu memuat ulang video sekali-dua kali untuk
  memasang kembali layer video.
- **Kembali ke beranda menghentikan audio.** `play`/`ensure` memasang listener
  `hashchange`/`popstate` di dalam halaman; begitu hash keluar dari
  `#/watch…`, `pauseVideo()`/`stopVideo()`/`video.pause()` dipanggil. Ini
  murni JS di halaman, bukan daemon (hilang saat reload, dipasang ulang).
- **Selaras hash.** Saat video diganti lewat API di halaman watch, router
  YouTube TV tetap menunjuk video lama; `play` menulis
  `history.replaceState(... '#/watch?v=<id>&list=RD<id>')` agar `status`
  konsisten dengan yang benar-benar diputar.
- **Auto-ensure saat port CDP mati.** Perintah yang butuh CDP (`play`,
  `resume`, `front`, `watch`, `repeat`, `seek`, `pause`, `stop`, `back`,
  `fwd`) menjalankan `ensure` lebih dulu lalu melanjutkan perintah.
  `status`, `port`, `vol`, `mute` sengaja tetap read-only / UPnP dan tidak
  menyalakan TizenBrew.
- **Auto-detect IP TV (tanpa IP hardcode).** Prioritas: env `TV_HOST` →
  `TV_HOST` di `/root/tv/config.env` → ARP `/proc/net/arp` by MAC
  `04:CB:01:E7:7E:5A` (sama seperti `/root/tv/scripts/tvconfig.py`).
  Set `TV_HOST` atau jalankan `/root/tv/scripts/discover.sh` bila IP DHCP berubah.
- **Power on/off idempoten.** `tvplay on`/`off` memanggil helper
  `/root/tv/scripts/tv_power.py`: baca `PowerState` REST `:8001`, kirim
  `KEY_POWER` lewat WS remote `:8002` (token `TV_TOKEN` di `config.env`),
  lalu tunggu state berubah. `KEY_POWERON` dan WoL/WLAN tidak bekerja di
  firmware ini. Tidak butuh CDP.
- **Tanpa watcher/daemon.** Tidak ada proses yang tersisa setelah perintah
  selesai; andalkan `play -r` untuk loop.
- **Pencarian selalu memakai hasil teratas.** Tidak ada opsi nomor hasil
  (`-n`/`--result`/`pick` sudah dihapus di v1.0.5 karena urutan grid YouTube
  TV tidak bisa dipetakan andal ke nomor baris).

## Verifikasi

- Sukses = di route player: `location.hash` memuat `watch` (bukan `#/`),
  `wt=1` (elemen `YTLR-WATCH` terpasang), `vid` sama dengan target,
  `dur > 60`, `t` maju, `paused=false`, `muted=false`.
- Beranda YouTube TV ikut memutar preview thumbnail (muted) yang bisa punya
  `vid`/`dur`/`t` sama → jangan pakai itu sebagai bukti.
- Laju frame `video.getVideoPlaybackQuality().totalVideoFrames` bisa dipakai
  mendeteksi layar hitam (0–6 fps), tetapi **tidak selalu benar** (pernah 60
  fps saat layar tetap hitam).

## Kecepatan terukur (STB Armbian, 2026-12-14)

| Operasi | Waktu |
|---|---|
| `status` / `repeat get` | 30–50 ms |
| `ensure` (setelah minimize) | 0,5–1 s |
| `play` warm (sudah di player/beranda) | ~3,4–3,9 s |
| Cold start (TizenBrew boot + modul + profil) | ~24 s |
| Auto-ensure (port mati) + lanjut perintah | ~8–12 s |

## Konfigurasi

- IP & token WS Samsung: `/root/tv/config.env` (`TV_HOST`, `TV_TOKEN`);
  fallback token REST/WS: `/root/opencode/samsung_tv_token.json`
- Helper power: `/root/tv/scripts/tv_power.py` (dibutuhkan `tvplay on|off`);
  resolver IP Python: `/root/tv/scripts/tvconfig.py`
- Cache: `/root/tv/data/` (`cdp_port`, `loop`, `last_vid`, `last_pos`,
  `search_cache`)
- App TizenBrew: `xvvl3S1bvH.TizenBrewStandalone`

## Riwayat

Lihat [`CHANGELOG.md`](CHANGELOG.md). Rilis saat ini: **v1.0.11** (auto-detect IP tanpa hardcode + `tvplay on|off` idempoten).
