# sfprog

Dump, decode and re-program SFP/SFP+ transceiver EEPROMs (SFF-8472) from Linux.

Switches from many vendors refuse third-party optics: they check an OEM coding block in the
module EEPROM. sfprog reads that block from a coded module and writes it onto a programmable
generic module, so the generic one works in vendor-locked equipment (HP/Aruba, Alcatel-Lucent,
...). It's also a general SFP diagnostics and backup tool.

- One C file, no dependencies: glibc, musl, gcc, clang, static builds, OpenWrt package.
- Uses any i2c-dev bus: router/SBC cages found via the device tree, or USB-I2C adapters. On NICs
  that hide the bus it falls back to ethtool, which is read-only.
- Writes are safe: backup, diff, confirmation, only changed bytes, page-sized writes with ACK
  polling, read-back verification, SFF-8472 password unlock.

## Build

```sh
make && make check          # check = offline tests against a simulated module
make static                 # portable static binary
```

OpenWrt: `ln -s $PWD/openwrt/sfprog <buildroot>/package/` then `make package/sfprog/compile`.
Needs `i2c-dev` and root.

## Use

```sh
sfprog list                                  # cages, buses, inserted modules
sfprog -i eth1 info                          # decode ID, checksums, OEM area, DDM
sfprog -i eth1 dump --store eeproms          # -> eeproms/<vendor>/<pn>/<serial>/{a0,a2}.bin info.txt
sfprog -b 4 write eeproms/FS/.../a0.bin --dry-run
sfprog -b 4 write eeproms/FS/.../a0.bin      # backup, confirm, write, verify
sfprog edit a0.bin -o new.bin --sn X123      # edit fields, checksums fixed
sfprog diff a.bin b.bin                      # byte diff with field names
```

Target: `-i IFACE` or `-b BUS` (`/dev/i2c-N`). `sfprog --help` and `man ./sfprog.8` have the rest.

Cloning: write the **whole** A0h page (the default). OEM coding goes past byte 127, and the
digest is probably computed over the serial number, so keep that unchanged. Write-protected
modules need the vendor's password (`--password`). After writing, re-seat the module.

## OEM coding

| OEM | A0h bytes | Contents |
|---|---|---|
| HP ProCurve/Aruba | 96-144, 162-241 | `HP` + flags, `J9150A`, `1990-3878`, 16-byte digest @128, "HP ProCurve Proprietary..." text |
| Alcatel-Lucent/Nokia | 96-141 | `3HE00028CAAA01`, `ALA`, CLEI `IPUIBDLDAA`, check byte @127, `TL:` tag |

## EEPROM collection

<!-- stats:begin (make stats) -->
No dumps published yet.
<!-- stats:end -->

Contributions welcome: `sfprog -i ethX dump --store eeproms`, `make stats`, open a PR
([details](eeproms/README.md)).

## Notes

- Keep the backups `write` makes. Use it only on hardware you own: re-coding can void vendor
  support.
- `list --scan` and `-b` access raw I2C buses. Know your board's bus layout first.

MIT license.
