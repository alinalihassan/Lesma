# Vendored libraries

C code compiled into `liblesma_crypto.a`, the C half of the `crypto` module (see
`src/runtime/crypto/` and the *Cryptography* section of `AGENTS.md`). Each directory keeps its
upstream licence file.

| Directory | Upstream | Version | Commit | Licence |
| --- | --- | --- | --- | --- |
| `monocypher/` | https://github.com/LoupVaillant/Monocypher (`src/`, `src/optional/`) | 4.0.3 | `ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f` | CC0-1.0 or BSD-2-Clause |
| `mlkem-native/` | https://github.com/pq-code-package/mlkem-native (`mlkem/`) | v2.1.0 | `4d69d6b0358e678e3a694ea1bb8404a41770f68e` | Apache-2.0 or ISC or MIT |
| `mldsa-native/` | https://github.com/pq-code-package/mldsa-native (`mldsa/`) | v2.1.0 | `c9999d77599a9f0f0281ad745ad59a83f177b22c` | Apache-2.0 or ISC or MIT |

Only the portable C sources are kept: the `native/` backends (hand-written assembly for x86-64 and
AArch64) and the `*_asm.S` bundles are removed, since the WebAssembly build cannot use them.

To update one: copy the same paths from the new release, delete `src/native`, `src/fips202/native`
and the `*_asm.S` file again, update this table, bump `LESMA_WASM_RUNTIME_REVISION` in
`tools/llvm/toolchain.env`, and run the `crypto` tests natively and with `LESMA_TEST_WASM=1`.
