# EEPROM collection

One directory per physical module, as created by `sfprog dump --store eeproms`:

```
<vendor>/<part number>/<serial>/
    a0.bin     A0h (0x50) 256 B: identity, compliance, OEM coding
    a2.bin     A2h (0x51) 256 B: DDM thresholds/calibration + live values at dump time
    info.txt   sfprog decode, version, date
```

To contribute: dump unmodified modules only (say so in the commit if one has been re-coded),
keep the serial numbers (OEM digests are computed over them), then run `make stats` to refresh
the README table.

Dumps are raw data read from the modules as they shipped. They are not covered by the project's
MIT license, and no rights are claimed over them.
