# Freefall (Windows installer mirror)

Lume's own copy of the Freefall installer, so the call button never depends on the upstream release page being up.

- File: `Freefall-windows-x64.msi`
- Size: 30,965,847 bytes
- SHA-256: `3d8e58fe9de50db96f83176f8855cac56ed002b3a0c885660820832f03c96da9`
- Version: v0.3.0 (17 December 2026)
- Source: https://github.com/walidboulanouar/freefall
- License: MIT. See `LICENSE.txt` (Copyright (c) 2026 Freefall contributors).

`SHA256SUMS` is the upstream release's own checksum file, unmodified.

Lume checks the SHA-256 above before it hands the file to msiexec, and installs it silently.
