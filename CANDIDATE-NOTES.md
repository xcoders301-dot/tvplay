# tvplay — kandidat hardening (BUKAN build final)

Folder ini adalah branch `candidate/hardening`, disalin dari checkout bersih
`xcoders301-dot/tvplay` @ `main` yang source-nya identik dengan
`/root/tv/scripts/tvplay.c` (md5 `2ed260a9cac9b47298b2c4080634a1a4`).

Status: **kandidat**. Binary aktif `/usr/local/bin/tvplay` dan source aktif
`/root/tv/scripts/tvplay.c` sengaja TIDAK diubah. Keputusan promosi ke build
final ada di tangan user.

Build: GitHub Actions `build-tvplay` (workflow `.github/workflows/build.yml`),
bukan kompilasi lokal di STB. Artifact diunduh ke folder ini sebagai
`tvplay-candidate-aarch64` untuk dibandingkan dengan binary aktif.

Perilaku yang tidak boleh berubah saat hardening:
- CDP + `window._yttv.Gn.loadVideoById`, TizenBrew/TizenTube.
- Tanpa Cast/DIAL/Lounge, tanpa daemon/watcher.
- Sukses = hash `#/watch`, `vid==target`, `dur>60`, `t` maju, `paused=false`, bukan preview muted.
- Search tetap memutar hasil teratas; `-r`/loop persistent; back-guard tetap menghentikan audio saat keluar watch.
- Format state di `/root/tv/data/` tetap kompatibel.
