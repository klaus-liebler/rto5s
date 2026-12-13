# VTS test scripts (BACnet Visual Test Shell)

`scripts/` holds the test scripts of the BACnet Visual Test Shell (VTS) 3.6.7, byte for byte as
published (`VTS_3.6.7.zip`, folder `Scripts`, without `Old/`; CRLF and Latin-1 are kept, see
`.gitattributes`). Source: the VTS project on SourceForge (<https://sourceforge.net/projects/vts/>).

VTS was written at the Building and Fire Research Laboratory of NIST. Its guide (`VTS3Guide.doc`
in the source distribution) states that the program and the source code are in the public domain.

The scripts run without VTS: `emulation/conformance/vts/vts.py` interprets them (the script
language as VTS 3.5.5's source defines it), against the test device `tests/vts/bacnet_vts_iut.cpp`
(ctest `bacnet_vts`) or a device over UDP. Which tests apply and why the others do not is in
`tests/vts/catalog.tsv`; see `docs/bacnet.md`, section "VTS scripts".
