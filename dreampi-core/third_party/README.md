# third_party

`lwip/` is lwIP 2.2.1 (tag STABLE-2_2_1_RELEASE, commit 77dcd25), BSD licence
(`lwip/COPYING`). Only `src/`, `COPYING` and `README` are kept. Our changes are
already applied; the same changes are in `patches/lwip-dreampi.patch`.

To check or upgrade:

    git clone https://git.savannah.nongnu.org/git/lwip.git
    git -C lwip checkout STABLE-2_2_1_RELEASE
    git -C lwip apply ../patches/lwip-dreampi.patch
