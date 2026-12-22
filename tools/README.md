# Build tools

Called by the build and the tests; what a developer runs is in
[`scripts/dev`](../scripts/dev/README.md).

| File | What it does |
| --- | --- |
| `bin2c.py` | Embeds a binary file as a C array |
| `boot-sign.py` | Makes the build's key and signs what the loader checks |
| `efi-sign.py` | Signs an EFI program for UEFI Secure Boot (used by the Secure Boot test) |
| `efi_pe_fixup.py` | Corrects and checks the loader's PE header so firmware accepts it |
