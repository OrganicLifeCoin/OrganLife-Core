Easy Build Guide
================

Quick overview of building OrganicLife Core with Autotools and static dependencies.
CMake and vcpkg builds have been retired.

Quick Start
-----------

Build with static dependencies (recommended for production and releases):
```bash
./scripts/build-depends.sh --jobs 2
./src/qt/organiclife-qt
```

Build against system dependencies:
```bash
./autogen.sh
./configure --without-libs
make -j$(nproc)
```

Prerequisites
-------------

See OS-specific guides:
- `doc/build-macos.md`
- `doc/build-linux.md`
- `doc/build-windows.md`

Common requirements:
- Git, C++17 compiler
- Autotools (`autoconf`, `automake`, `libtool`, `pkg-config`)
- Rust (`rust-toolchain` pinned to `1.91.1`, `cargo`)
- `libsodium`

Build Options
-------------

`./scripts/build-depends.sh` supports:

```bash
--no-gui       # Daemon only (faster)
--debug        # Debug build
--clean        # Clean rebuild
--jobs N       # Parallel jobs (default: auto)
--help         # Show all options
```

Build Outputs
-------------

Binaries are written under `src/`:
```
src/organiclifed        - Daemon
src/organiclife-cli     - CLI client
src/organiclife-tx      - Transaction utility
src/qt/organiclife-qt   - GUI wallet
```

Running
-------

```bash
# GUI wallet
./src/qt/organiclife-qt

# Daemon
./src/organiclifed -daemon
./src/organiclife-cli getblockchaininfo
./src/organiclife-cli stop

# Testnet
./src/organiclifed -testnet -daemon
```

Data Directories
----------------

- macOS: `~/Library/Application Support/OrganicLife/`
- Linux: `~/.organiclifecoin/`
- Windows: `%APPDATA%\OrganicLifeCoin\`

Backup `wallet.dat` - contains private keys.

Troubleshooting
---------------

**"cargo: command not found"**
```bash
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
source ~/.cargo/env
```

**Out of memory**
```bash
./scripts/build-depends.sh --jobs 2
```

**Clean rebuild**
```bash
./scripts/build-depends.sh --clean
```
