# Third Party

Carefully reviewed external dependencies and imported components.

- `mbedtls/`: Mbed TLS 3.6.5, pinned as a Git submodule for the hosted TLS
  adapter. Release automation must record the submodule revision in the SBOM
  and track upstream security advisories before promotion.
- `spleen/`: the 8x16 size of Spleen 2.3.0, Frederic Cambus' console font
  (BSD-2-Clause), as published; `scripts/dev/make-font.py` turns it into
  `kernel/io/font_data.h`, and `scripts/make-desktop-font.py` into the desktop's
  TrueType file.
