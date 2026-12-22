# SPDX-License-Identifier: MPL-2.0
import os

# Tests must never replace the browser live view's log (src/hw/line.py starts a new live.log per process):
# a test run during a live call used to swap the call's view for the test's output.
os.environ["SOFTV90_LIVE_LOG"] = ""
