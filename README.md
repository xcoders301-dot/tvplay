# tvplay

Kendali YouTube di Samsung TV (Tizen) dari STB Armbian lewat CDP — tanpa Cast/DIAL,
tanpa input UI buta, dan **tanpa Python**. Satu binary statis aarch64 sudah mencakup
auto-detect IP lintas subnet, auto minta token pairing, on/off TV, dan volume.

## Persyaratan instalasi

**STB (arm64):**
- Binary tunggal `tvplay` statis aarch64 (`/usr/local/bin/tvplay`, sudah termasuk
  OpenSSL statis untuk pairing WSS)
- `curl` dengan dukungan `--compressed` (pencarian judul + oEmbed, dipanggil binary)
- `/root/tv/config.env` (dibuat/diperbarui otomatis oleh binary) berisi
  `TV_HOST` dan `TV_TOKEN`; fallback token di `/root/opencode/samsung_tv_token.json`
- `/root/tv/data/` writable (cache port CDP, `search_cache`, `loop`, lock, cooldown pairing)
- Akses ke TV: port `8001` (REST + WS), `8002` (WSS remote), `9197` (volume UPnP),
  port CDP acak `30000–50000`; akses internet untuk pencarian YouTube

**TV:**
- Samsung Tizen dengan **TizenBrew** `xvvl3S1bvH.TizenBrewStandalone` + modul
  **TizenTube** aktif (app YouTube native tidak bisa dikendalikan)
- MAC `04:CB:01:E7:7E:5A`; **STB & TV wajib satu subnet/L2** agar pairing WSS `:8002`
  dan REST Bearer bisa mengeluarkan popup Allow (Samsung menolak klien lintas subnet
  dengan `ms.channel.timeOut` instan tanpa popup, walau Access Notification Always).
  Auto-detect IP tetap bekerja lintas subnet untuk CDP/UPnP.

IP TV **tidak di-hardcode** dan auto-sync: `env TV_HOST` → `config.env` yang masih
menjawab → ARP by MAC → discovery REST `/api/v2/` lintas subnet (verifikasi model
`UA55U8000FKXXD`), lalu memperbarui `TV_HOST` di `config.env`.

## Pasang

```bash
curl -fL -o /usr/local/bin/tvplay \
  https://github.com/xcoders301-dot/tvplay/releases/latest/download/tvplay
chmod 755 /usr/local/bin/tvplay
tvplay status
```

Tidak perlu wrapper ataupun skrip Python lagi. Build via workflow GitHub Actions
`build-tvplay` (membangun OpenSSL 3.3.2 statis arm64 dengan `no-comp` lalu
menautkannya ke `tvplay.c`). Rilis terbaru:
[xcoders301-dot/tvplay/releases](https://github.com/xcoders301-dot/tvplay/releases).

## Pemakaian

```bash
tvplay play [-r] "<judul|videoId|url>"   # putar (-r = loop)
tvplay status | pause | resume | stop | next
tvplay seek <+/-detik|detik> | back [detik] | fwd [detik]
tvplay repeat [get|on|off|toggle]
tvplay vol [get|0-100|+N|-N] | mute [get|0|1|on|off]   # UPnP, tanpa CDP
tvplay on | off                          # power standby (idempoten, tanpa CDP)
tvplay ensure | front | port
```

Tambahan: `-q` / `--quiet` menyembunyikan log `[tvplay]`. Perintah `watch` masih ada
untuk diagnosing, tapi **tidak disarankan** (tanpa daemon/watcher; pakai `play -r`).

## Perilaku

- `play` mencari objek player di `window._yttv` yang memiliki `loadVideoById` +
  `getVideoData` secara dinamis (dulu `Gn`, sekarang `Mn`; nama minified YouTube TV
  bisa berubah, `Gn` kini dipakai service internal) lalu memanggil `loadVideoById()`
  tanpa ketik/klik UI. Sukses bila `vid` cocok, `t` maju, `paused=false`, tidak muted,
  `dur > 1`, pemutar siap, dan `hash` berisi `watch`.
- `on`/`off` baca `PowerState` REST lalu kirim `KEY_POWER` lewat WSS `:8002`;
  `standby` (kadang `""` saat transisi) dianggap mati dan tidak mengirim tombol
  bila sudah di state target (`KEY_POWERON`/WoL tidak bekerja).
- Auto-ensure bila port CDP mati, kecuali perintah baca-saja (`status`, `port`, `vol`, `mute`).
- **Auto token pairing:** bila REST `401` (token hangus, mis. setelah TV reset/duid
  berubah), binary otomatis membuka WSS `:8002` dan menunggu persetujuan
  **Allow / Izinkan** di TV (default `TV_PAIR_WAIT=120` detik), menyimpan token
  baru ke `samsung_tv_token.json` + `config.env`, lalu melanjutkan perintah.
  Cooldown 600 detik agar tidak memunculkan prompt tiap panggil; paksa dengan
  `TVPLAY_PAIR=1 tvplay play ...`.
- Tanpa daemon/watcher; untuk loop pakai `play -r`.

Lihat [`CHANGELOG.md`](CHANGELOG.md) untuk riwayat versi.
