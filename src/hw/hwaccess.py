# SPDX-License-Identifier: MPL-2.0
"""Can this user open the modems?  Root always can; otherwise the udev rule
dreamdial/60-dreampi-modems.rules grants plugdev/seat access to the Apple
USB Modem (05ac:1401) and the Lenovo USB Modem (17ef:7000, /dev/ttyACM*)."""
import glob, os, sys

APPLE = ("05ac", "1401")


def _usb_node(vid, pid):
    for d in glob.glob("/sys/bus/usb/devices/*"):
        try:
            if (open(d + "/idVendor").read().strip(), open(d + "/idProduct").read().strip()) == (vid, pid):
                bus = int(open(d + "/busnum").read()); dev = int(open(d + "/devnum").read())
                return "/dev/bus/usb/%03d/%03d" % (bus, dev)
        except OSError:
            continue
    return None


def require(tty=None, what="the modems", apple=True):
    """Exit with a helpful message unless the Apple modem (unless apple=False) and tty, if given,
    can be opened read/write by this process."""
    if os.geteuid() == 0:
        return
    bad = []
    node = _usb_node(*APPLE) if apple else ""
    if node is None:
        bad.append("Apple USB Modem 05ac:1401 not found")
    elif node and not os.access(node, os.R_OK | os.W_OK):
        bad.append("no access to " + node)
    if tty and not os.access(tty, os.R_OK | os.W_OK):
        bad.append("no access to " + tty)
    if bad:
        sys.exit("cannot open %s (%s): install dreamdial/60-dreampi-modems.rules, or run with sudo"
                 % (what, "; ".join(bad)))
