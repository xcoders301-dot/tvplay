# Changelog

> Catatan: entri sebelum v1.0.14 memakai helper Python; sejak v1.0.14 `tvplay`
> adalah satu binary C statis tanpa Python.

## v1.0.16 — 2026-12-25

- **`tvplay off` tidak lagi error palsu:** Samsung REST melaporkan
  `PowerState="standby"` (kadang `""` saat transisi), bukan `"off"`, dan
  transisi bisa melebihi 15 detik. Kini `power_matches()` menerima
  `standby`/`off`/`""` untuk kondisi mati dan window tunggu diperpanjang ke
  20 detik.

## v1.0.15 — 2026-12-25

- **Resolver API player dinamis:** YouTube TV mengubah nama modul ter-obfuskasi
  di `window._yttv` (`Gn` -> `Mn`, sementara `Gn` kini objek service internal
  `{serviceId}`), sehingga `tvplay` gagal dengan `no loadVideoById` / `ensure gagal`.
  Kini semua pemanggilan mencari objek player yang punya `loadVideoById` +
  `getVideoData` secara otomatis (tetap kompatibel dengan `Gn` lama), jadi
  tidak lagi bergantung pada satu nama simbol minified.

## v1.0.14 — 2026-12-24

- **Satu binary, tanpa Python:** semua helper (`tvconfig.py`, `tv_pair.py`,
  `tv_auto.py`, `tv_power.py`, `tvplay-wrapper`) kini diimplementasikan langsung
  di `tvplay.c`. Cukup pasang satu file `/usr/local/bin/tvplay`.
- **Auto-sync IP lintas subnet di C:** discovery REST `/api/v2/` paralel pada
  subnet kandidat + verifikasi model `UA55U8000FKXXD`, memperbarui `TV_HOST` di
  `config.env` otomatis saat TV berpindah subnet.
- **Auto pairing WSS di C:** OpenSSL statis untuk `wss://:8002`; bila REST 401,
  binary memunculkan popup **Allow / Izinkan** di TV, menyimpan token baru ke
  `/root/opencode/samsung_tv_token.json` dan `TV_TOKEN` di `config.env`, lalu
  mengulang perintah. `TV_PAIR_WAIT` (default 120 dtk), cooldown 600 dtk,
  `TVPLAY_PAIR=1` untuk memaksa. **Catatan:** pairing WSS & REST Bearer hanya
  bekerja bila STB dan TV satu subnet/L2; di subnet lain Samsung menolak instan
  dengan `ms.channel.timeOut` tanpa popup Allow (CDP tetap lolos lintas subnet).
- **`on`/`off` langsung di C:** REST `PowerState` + `KEY_POWER` via WSS, tanpa
  `tv_power.py`.
- Workflow CI membangun OpenSSL 3.3.2 statis arm64 dari source (`no-comp`) lalu
  menautkannya ke `tvplay.c` (bukan `libssl-dev:arm64` distro).

## v1.0.13 — 2026-12-24

- **Auto-sync IP lintas subnet:** `tvconfig.py` kini memverifikasi identitas TV
  via REST `/api/v2/` (tanpa token) pada subnet kandidat (lokal/gateway/historis/
  umum) bila `config.env` atau ARP tidak menjawab, lalu memperbarui `TV_HOST`.
  Mengatasi TV berpindah subnet (mis. `192.168.50.x` → `192.168.52.x`) yang tidak
  terlihat lewat ARP.
- **Auto minta token pairing:** `tv_auto.py` + `tvplay-wrapper` memeriksa token
  REST sebelum perintah yang membutuhkannya; bila 401, otomatis memanggil
  `tv_pair.py` (coba pairing tanpa token agar popup **Allow / Izinkan** muncul di
  TV, retry sampai disetujui / `TV_PAIR_WAIT`, default 120 detik) lalu menyimpan
  token baru ke `/root/opencode/samsung_tv_token.json` dan `TV_TOKEN` di
  `config.env`, dan melanjutkan perintah. Cooldown 600 detik; paksa `TVPLAY_PAIR=1`.
- `tvplay.c` tidak berubah (sama dengan v1.0.12); tidak perlu build ulang binary.

## v1.0.12 — 2026-12-23

- **`vol`/`volume` mendukung nilai relatif** `+N` / `-N` (dan `+`/`-` = ±1),
  dihitung dari volume saat ini lalu di-clamp ke `0..100`. Absolut `0-100`
  dan `get` tetap seperti sebelumnya. Contoh: `tvplay vol -3`, `tvplay vol +5`.

## v1.0.11 — 2026-12-22

- **Tanpa IP hardcode:** `TV_HOST` di-resolve otomatis: env `TV_HOST` →
  `/root/tv/config.env` → ARP `/proc/net/arp` by MAC `04:CB:01:E7:7E:5A`
  (selaras dengan `/root/tv/scripts/tvconfig.py`). Fallback IP statis dihapus.
- **Perintah `tvplay on` / `tvplay off`:** idempoten, lewat helper baru
  `tv_power.py` (REST `PowerState` + WebSocket remote `:8002` `KEY_POWER`,
  token `TV_TOKEN` di `config.env`, fallback `samsung_tv_token.json`),
  menunggu perubahan state sampai 15 detik. Tidak memerlukan CDP.
- Helper `tv_power.py` ikut disimpan di repo (dihapus di v1.0.14).

## v1.0.10 — 2026-12-15

- **Status lebih robust (fix `OK=false` palsu):** `read_state` ambil `t/dur/paused/vid` dari elemen `<video>` + fallback hash `#/watch?v=...`, dan retry 1x saat eval CDP gagal/transient. Mengurangi kasus video sudah jalan tapi status terbaca kosong (`vid=`/`dur=0`/`t` tidak maju).

## v1.0.9 — 2026-12-15

- **`pause`/`resume`/`stop` lebih andal:** selain memanggil API internal YouTube TV (`pauseVideo`/`playVideo`/`stopVideo`), kini juga mem-pause/play elemen `<video>` langsung dan melaporkan status aktual (`paused`/`playing`/`stopped`) dari state video. Mengatasi kasus API internal mengembalikan "no" / tidak berefek.
- **Mode senyap saat gagal `play`:** dengan `-q/--quiet`/`TVPLAY_QUIET=1`, baris `warn: ...` pada kegagalan `play` tidak dicetak lagi (status `OK=false` + exit code tetap).

## v1.0.8 — 2026-12-15

- `next` pakai UI tombol transport native YouTube TV (`aria-label="Next"`) via klik CDP, bukan API `nextVideo()`/videoId watch-next.
- Jika tombol belum ada, scroll kebawah 1x untuk memunculkan kontrol lalu klik.
- `prev` dihapus (perilaku Previous di YouTube TV tidak konsisten: sering hanya restart).

## v1.0.6 — 2026-12-15

- **Mode senyap (`-q` / `--quiet` / `TVPLAY_QUIET=1`)**: semua log status `[tvplay]` ke stderr bisa dibisukan. Output hasil (stdout) tetap normal.
  - Contoh: `tvplay -q play "judul"` atau `TVPLAY_QUIET=1 tvplay status`
- `TVPLAY_DEBUG` / `TVPLAY_TRACE` tetap berfungsi seperti sebelumnya (hanya aktif bila diset), dan kini juga ikut dibisukan oleh mode senyap.

## v1.0.5 — 2026-12-15

### Perubahan

- **Fitur `pick <N>` / `play -n|--result <N>` dihapus.** Urutan kartu hasil
  pencarian di YouTube TV tidak bisa dipetakan secara andal ke nomor baris
  visual grid (urutan DOM berbeda-beda, termasuk kartu Shorts), sehingga opsi
  pemilih hasil lebih baik dihilangkan. `tvplay play "<judul|id|url>"`
  kembali ke perilaku semula: selalu membuka **kartu hasil teratas**
  (kiri-atas), tanpa indeks, scroll khusus, atau fokus Arrow tambahan.
- `next` / `prev` tetap tersedia (`prev` kemudian dicabut di v1.0.8); repeat dimatikan saat perpindahan lalu
  dipulihkan seperti sebelumnya.

### Build

- Commit `e0cc0a8`, GitHub Actions run `49373236229` (sukses). Binary aarch64
  statis dipasang di `/usr/local/bin/tvplay` dengan hash
  `sha256 c61ca9683fd4ef5cd5838fb1bd0f43c8c7158a11aa0aa201fb842d5c86843504`.

## v1.0.4 — 2026-12-14

### Perbaikan

- **Klip pendek tidak lagi dianggap gagal.** Verifikasi `play` dulu mensyaratkan
  `dur>60` untuk membedakan preview thumbnail di beranda. Padahal preview sudah
  tertutup oleh `on_watch`/`watch_visible` + `muted`. Akibatnya video sah yang
  cuma 7,9 detik (mis. "suara merpati") dilaporkan `OK=false`, memicu retry,
  pembuangan cache, dan jalur recovery yang tidak perlu.
- Kriteria baru: durasi hanya harus terbaca (`dur>1`), route watch benar, vid
  cocok, `paused==0`, tidak muted, dan `readyState>=2` atau `t>0.2`. Untuk video
  yang di-loop, `t` yang mundur saat reset ke 0 tidak lagi dianggap kegagalan.
- Berlaku konsisten di `play`, `front`, dan `watch`.

## v1.0.3 — 2026-12-14

Build final hasil audit source `tvplay.c`. Branch kerja `candidate/hardening`
di-merge ke `main`; binary dirilis sebagai aset `tvplay` pada release `v1.0.3`.

### Perbaikan

- **Fail-closed CDP:** exception `Runtime.evaluate` tidak lagi dikembalikan
  sebagai hasil sukses. Satu helper `json_ok()` dipakai oleh loop, load,
  reload, seek, repeat, dan restore.
- **Status & exit code konsisten:** `ensure` tidak lagi mencetak `OK=true`
  sambil mengembalikan `rc=4`. `front` diverifikasi nyata (route watch, video
  sesuai, tidak paused, posisi maju) sebelum dinyatakan sukses.
- **Auto-ensure saat port CDP mati:** perintah yang butuh CDP (`play`,
  `resume`, `front`, `watch`, `repeat`, `seek`, `pause`, `stop`, `back`,
  `fwd`) menjalankan `ensure` lebih dulu lalu melanjutkan perintah.
  `status`, `port`, `vol`, `mute` sengaja tetap read-only / UPnP.
- **Recovery lebih aman:** `recover_reload()` menandai reload sehingga cek
  layer video dan stabilitas pasca-recovery benar-benar jalan. Back-guard
  dipasang ulang setelah `play`/`ensure`/`front`.
- **Deadline absolut:** `cdp_call`, `wait_for_player_api`, pemilihan profil,
  reload, dan `recover_foreground` tidak lagi mengalikan timeout per retry.
- **Navigasi watch:** `load_at()` tidak lagi memakai trik
  `location.hash='#/watch?v=…'` yang diabaikan YouTube TV.
- **State & cache:** `cdp_port`, `loop`, `last_vid`, `last_pos`, `watch.pid`
  ditulis atomik (`.tmp` + `rename`). `search_cache` dedupe/kompaksi, memakai
  entri terbaru, dan dibuang saat play gagal.
- **WebSocket/CDP:** frame terfragmentasi dikumpulkan sampai FIN, payload
  dibatasi 8 MB, id balasan dicocokkan persis, noise event dibatasi.
- **UTF-8 & keyboard:** `\uXXXX` + surrogate pair → UTF-8; teks non-ASCII
  tidak lagi dibuang; verifikasi ketikan mensyaratkan awalan persis.
- **Watcher:** PID divalidasi lewat `/proc/<pid>/cmdline` sebelum dihentikan;
  file basi dibersihkan. Tetap tanpa daemon.

### Verifikasi (STB Armbian, 2026-12-14)

- `play -r "cuma kamu reggae"` → `KP62t8sEOLE`, repeat on, route watch,
  `t` maju. Diuji via pencarian UI dan jalur warm.
- `play -r "kangenband cinta sampai mati"` → `Xt0pDDsdbzw`, repeat on.
  Diuji via pencarian UI, warm replay, recovery webview hidden, dan jalur
  auto-ensure saat port CDP mati.
- `status`, `port`, `repeat get`, `vol get`, `mute get`: output kandidat dan
  binary lama identik sebelum promosi.
- Build CI: `.github/workflows/build.yml`, `workflow_dispatch` dari `main`.

Hash binary rilis (aarch64, statis, stripped):

```
sha256 f4fde11ad4130aac9d53531da4d98dc3e105b941f3417fef16546d7d9752ecf4
```
