# Startup screen art

`bell-road-1920x1200.jpg` is the background of the progress screen shown while shaders compile at
the first start (`gpu/shim/bbport_startup_screen.cpp`, `BB_STARTUP_SCREEN`). It is "The Bell
Road", an original procedural illustration made for bbport with an LLM coding assistant: drawn by a Python/Pillow
program from geometry and seeded noise, with no game assets, screenshots, logos, traced art or
third-party artwork. 1920 x 1200 sRGB, JPEG quality 88 (SHA-256
`afe090aac8dba073c3eb23c259b5110932a882b43463161b787a6089bdde1347`), embedded into libbbgpu at
build time. It is part of bbport under the project's licence (NOTICE).

The screen's layout follows the design's specification: the title "Preparing the Hunt" in
IM FELL English, the count, share and time left in Crimson Text SemiBold (both SIL Open Font
License 1.1, in `gpu/third_party/fonts` with their `OFL-*.txt`), the oxblood progress bar with its
ember, two drifting fog layers. The art is scaled to cover 16:10 to 16:9 and faded into
`#040607` beyond that.
