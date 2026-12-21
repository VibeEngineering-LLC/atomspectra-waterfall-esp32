# Spectrum accumulation and recovery for Waveshare ESP32-S3-ETH

This experimental branch targets the N16R8 board and ESP-IDF 5.4.4. It retains the board-specific update policy of the sd23.1 branch. No device tests have been performed for this revision.

## Firmware build

Install the Espressif Rust toolchain with the ESP32-S3 target and rust-src. Load its environment, then run the following command from the repository root **before** the first ESP-IDF configuration.

```sh
cargo +esp build --manifest-path rust/Cargo.toml --locked --release --target xtensa-esp32s3-espidf -Zbuild-std=core --target-dir rust/target
```

Repeat after changing Rust sources. The firmware links the archive at `rust/target/xtensa-esp32s3-espidf/release/libwf_restore.a`. With the archive present, follow the Waveshare build procedure in [the board guide](../docs/WAVESHARE-S3-ETH.md). The existing `scripts/eth23/build.sh` expects a fresh ESP-IDF environment and applies patches to its dependencies. Its build directory must have access to the archive.

## Checks from the repository root

```sh
cargo +stable test --locked --manifest-path rust/Cargo.toml
python -B rust/verification/check.py
python -B rust/proof/check.py run1
```

Use a new name for each AnTT run. Set `VERUS`, `ANTT` and `ANTT_CORE` to executable paths or put the tools on PATH. Verus needs its matching Rust toolchain. The AnTT runner checks both kernels on Linux and the new kernel elsewhere when compatible tools are available. The model was tested with AnTT from anthropics/rattle revision `3237c1496bb7566637d2bacf51c67d8c984d4e56`. Output goes to `rust/proof/runs` or `ANTT_RUNS`.

The C interface smoke test uses a host library. For example, with MSVC in a developer PowerShell session, using the default target directory:

```powershell
cargo +stable build --locked --release --manifest-path rust/Cargo.toml
cl /nologo /O2 /std:c11 /MD /Forust/target/ffi.obj /Ferust/target/ffi.exe rust/verification/ffi.c rust/target/release/wf_restore.lib advapi32.lib ws2_32.lib bcrypt.lib userenv.lib ntdll.lib kernel32.lib ole32.lib synchronization.lib
./rust/target/ffi.exe
```

## Scope of the guarantees

The device sends a cumulative histogram. The gateway adds the latest 8192 channels to a saved base. A detected restart promotes the previous display to the new base before merging. Every channel saturates at the maximum unsigned 32-bit value. The device sum uses 64 bits.

- Verus checks Rust loop invariants, channel monotonicity for a published frame, the sum including mathematical overflow, and replay under the preconditions of `checked_replay`. The generator reads the production bodies and adds specifications and proof code. The checked file includes two verification wrappers. The run passed 32 checks and rejected five deliberate errors.
- AnTT checks a separate natural-number model. The two Linux kernels accepted the same 31 statements. The runner rejects six mutated models. The correspondence to Rust was reviewed manually.
- A replay must match the saved data and must have no new reset indication. A false restart indication may lead to double counting. Counts above the display limit cannot be recovered per channel from the stored format. Older snapshots may lack the precise previous sum.
- The C caller owns storage, locking, USB sessions, buffer lifetimes and alignment. Proofs assume valid, non-overlapping arrays as documented in [the interface](../main/spectrum_rust.h). They do not certify power-loss behavior, the compiler or the binary.

The status endpoint exposes `spectrum_restore`, `reset_delivery` and `backup_io_skipped`. After repeated read errors the gateway protects the affected storage until restart. A reset reported as sent has completed USB transmission. The device does not acknowledge execution. A changed USB session requires TCP clients to reconnect.
