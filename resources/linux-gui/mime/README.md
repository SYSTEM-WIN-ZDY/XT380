# Minimal PNG MIME configuration

These original Apache-2.0 data files describe the PNG signature for the local
Linux desktop compatibility test. They contain no shared-mime-info database
or implementation. They are not a complete desktop MIME database.

The selected GdkPixbuf library includes its PNG decoder but selects it through
GIO content detection. GTK's embedded icon streams have no filename, so a glob
alone cannot select that decoder. `magic` uses the published Shared MIME-info
format: its complete byte sequence is constructed by this Python expression:

```python
b'MIME-Magic\x00\n[80:image/png]\n>0=\x00\x08\x89PNG\r\n\x1a\n\n'
```

The test runtime installs only `magic`, `globs2` and `types` into
`/usr/share/mime`. The runtime lock records each input hash and its original
license. No PNG plugin, additional image decoder or host MIME compiler is
required. A real GIO/GdkPixbuf regression tests detection and stream decoding
with the system MIME directories excluded.
