# Changelog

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
