"""Runs dreampi-core's C unit tests (normal build + AddressSanitizer/UBSan) from pytest."""
import os
import shutil
import subprocess

import pytest

CORE = os.path.join(os.path.dirname(__file__), "..", "dreampi-core")


@pytest.mark.skipif(not shutil.which("make") or not shutil.which("cc"), reason="needs make and a C compiler")
def test_dreampi_core_c_tests():
    res = subprocess.run(["make", "-s", "-C", CORE, "test"], stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, timeout=300)
    assert res.returncode == 0, res.stdout
    assert "0 failed" in res.stdout
