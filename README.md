# erratum4193794-ounce

Switch 2 NRO for Kaihen that checks whether ARM Erratum 4193794, CVE-2025-10263, is reachable on Horizon OS. Not an exploit. It flips its own heap pages from RW to R while a second core writes to them and checks if any store lands late.

## Usage

Drop `erratum4193794.nro` into `sdmc:/switch/` and launch it from hbmenu.

- `A` start or resume sweep, 150 combos, 30M rounds
- `X` 10k-round smoke test
- `Y` reset checkpoint
- `B` pause
- `+` exit

Logs and checkpoints go to `sdmc:/switch/erratum4193794/`. If a combo crashes the app, that is a normal data abort. Relaunch and hit `A` to skip it and keep going.

## Build

Needs `devkitA64`, `switch-tools`, and `libounce` under `$DEVKITPRO`:

```bash
export DEVKITPRO=/opt/devkitpro
export PATH="$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH"
make
```

## Credits

Ported to Kaihen and `libounce` by [OkBruh](https://github.com/OkBruh) from [erratumcheck](https://github.com/mikedejesushuembesrodriguez-max/erratumcheck), originally built on [pepsipu/ns2jb](https://gitlab.com/pepsipu/ns2jb).
