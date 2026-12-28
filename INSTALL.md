<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Inference Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# INSTALL — build and install `inference-translator`

`inference-translator` is an autotools project in C23. On **GNU/Hurd**
it produces the POSIX translator mounted on `/inference`; on any other
host it produces a portable verification binary plus the interactive
`inference` client.

## 1. Prerequisites

Common: a C23 compiler (recent `gcc`), `make`, autoconf, automake,
libtool.

- **Debian GNU/Linux**:
  ```sh
  sudo apt install build-essential autoconf automake libtool libncurses-dev
  ```
  (`libncurses-dev` is optional: without it, the `--cli` prototype is
  simply absent.)
- **Debian GNU/Hurd** (in the VM, see `hurd-vm/README.md`):
  ```sh
  apt update
  apt install build-essential gcc hurd-dev gnumach-dev git make autoconf automake libtool
  ```
  Note: on hurd-amd64, `hurd-dev` installs `idvec.h` into
  `/usr/include/x86_64-gnu/` and not `/usr/include/hurd/`; if the
  build fails on `hurd/idvec.h`, do:
  ```sh
  ln -sf /usr/include/x86_64-gnu/idvec.h /usr/include/hurd/idvec.h
  ```

## 2. Build

```sh
./autogen.sh                 # or: autoreconf -i
./configure                  # add --prefix=/usr if needed (default /usr/local)
make
make check                   # test suite (test_contract, test_fs, test_cli, test_posix)
sudo make install            # binaries + man page
```

Or in one go, automatic installation:

```sh
./scripts/install.sh                 # installs the dependencies if root, builds, tests, installs
./scripts/install.sh --no-check      # without the test suite
./scripts/install.sh --prefix=/usr   # changes the install prefix
./scripts/install.sh --help
```

## 3. What is installed

| File | Role |
|---|---|
| `/usr/local/bin/inference-translator` | On Hurd: the `/inference` translator. Elsewhere: verification binary (`--version`, `--help`, `--cli`). |
| `/usr/local/bin/inference` | Interactive client (`inference --mount /inference`, see `/help` in the client and `man inference`). |
| `/usr/local/share/man/man1/inference.1` | Man page `inference(1)`. |

## 4. Usage on GNU/Hurd

```sh
mkdir -p /inference
settrans -a /inference /usr/local/bin/inference-translator

echo "résume https://example.org/article" > /inference/prompt
cat /inference/request        # v1 contract JSON request
cat /inference/status         # parsed

inference --mount /inference  # interactive client (/help, /submit, /fetch URL, /stats, /quit)
```

The full stack (orchestrator, neurons, httpfs) is mounted by
`hurd-vm/launch_inference.py` — see `hurd-vm/README.md`.

## 5. Test in a GNU/Hurd VM (QEMU)

See `hurd-vm/README.md`: cdimage, `hurd_vm.py`, source injection
(`inject-src.sh`) or network clone, then `guest-inference.sh`.

## 6. Uninstall

```sh
sudo make uninstall
```
