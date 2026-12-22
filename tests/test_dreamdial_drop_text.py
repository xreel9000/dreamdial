# SPDX-License-Identifier: MPL-2.0
"""A normal hang-up must not be reported as a dropped call, on any softmodem line type; real
problems (including ATA-side ones) still must be."""
import os, sys
from types import SimpleNamespace
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "archive", "python-app"))
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "src", "hw"))
import dreamdial_engine as e
import sipline


def ata_why(ended):
    ans = sipline._SipAnswer.__new__(sipline._SipAnswer)
    ans.line = SimpleNamespace(call={"ended": ended})
    return ans.hangup_why


def test_hangups_are_normal():
    assert e.softv90_drop_text("Dreamcast hung up (no loop current)") is None    # Apple modem
    assert e.softv90_drop_text(ata_why("caller hung up")) is None                # ATA, SIP BYE
    assert e.softv90_drop_text(ata_why("caller cancelled")) is None


def test_real_drops_still_reported():
    assert e.softv90_drop_text("rate renegotiation timeout (no E)").startswith("Call dropped")
    assert e.softv90_drop_text("cleardown (the call ended by V.34 11.7)").startswith("Call dropped")
    assert e.softv90_drop_text(ata_why("no ACK from the ATA")).startswith("Call dropped")
