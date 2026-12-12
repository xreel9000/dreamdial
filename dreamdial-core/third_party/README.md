# third_party

`lwip/` is lwIP 2.2.1 (tag STABLE-2_2_1_RELEASE, commit 77dcd25), BSD licence
(`lwip/COPYING`). Only `src/`, `COPYING` and `README` are kept. Our changes are
already applied; the same changes are in `patches/lwip-dreamdial.patch`.

To check or upgrade:

    git clone https://git.savannah.nongnu.org/git/lwip.git
    git -C lwip checkout STABLE-2_2_1_RELEASE
    git -C lwip apply ../patches/lwip-dreamdial.patch

## mbedtls

`mbedtls/` is Mbed TLS 4.1.2 (LTS branch, supported until March 2029), Apache-2.0
(`mbedtls/LICENSE`, `mbedtls/tf-psa-crypto/LICENSE`). Taken from the release
tarball, which has the generated files the git tag lacks:

    https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-4.1.2/mbedtls-4.1.2.tar.bz2
    sha256 392215e5e4846df04e2f4c4516079303bd73edde837d8f3e68fb4d4d7ddf0126

Unmodified. Kept: `include/`, `library/`, `LICENSE`, `README.md`, and from
`tf-psa-crypto/`: `include/ core/ dispatch/ platform/ utilities/ extras/
drivers/builtin/ LICENSE README.md`. Removed: CMake/Make files, tests,
programs, docs, the everest and p256-m drivers. Our settings live in
`../port/mbedtls/`, not here.

To upgrade (stay on an LTS branch): download the new tarball, check its
sha256 against the release page, replace `mbedtls/` with the same subset, then
`make test` and `make wintest`.
