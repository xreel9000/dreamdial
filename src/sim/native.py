# SPDX-License-Identifier: MPL-2.0
"""ctypes binding to build/libsoftv90.so (built on demand) and endpoint wrappers for the harness."""
import ctypes as C
import subprocess
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT / "build" / "libsoftv90.so"


def _load():
    subprocess.run(["make", "-s", "-C", str(ROOT)], check=True)
    lib = C.CDLL(str(LIB))
    dp = C.POINTER(C.c_double)
    lib.sv_ansam_tx_new.restype = C.c_void_p
    lib.sv_ansam_tx_new.argtypes = [C.c_double]
    lib.sv_ansam_tx_run.argtypes = [C.c_void_p, dp, C.c_int]
    lib.sv_ans_rx_new.restype = C.c_void_p
    lib.sv_ans_rx_run.argtypes = [C.c_void_p, dp, C.c_int]
    lib.sv_ans_rx_detected.argtypes = [C.c_void_p]
    lib.sv_free.argtypes = [C.c_void_p]
    bp = C.POINTER(C.c_uint8)
    lib.sv_v21_tx_new.restype = C.c_void_p
    lib.sv_v21_tx_new.argtypes = [C.c_int, C.c_double, bp, C.c_int]
    lib.sv_v21_tx_run.argtypes = [C.c_void_p, dp, C.c_int]
    lib.sv_v21_tx_pos.argtypes = [C.c_void_p]
    lib.sv_v21_rx_new.restype = C.c_void_p
    lib.sv_v21_rx_new.argtypes = [C.c_int, C.c_double]
    lib.sv_v21_rx_run.argtypes = [C.c_void_p, dp, C.c_int]
    lib.sv_v21_rx_bits.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_v21_rx_carrier_events.argtypes = [C.c_void_p]
    ip = C.POINTER(C.c_int)
    lib.sv_v8_menu_encode.argtypes = [ip, bp]
    lib.sv_v8_menu_decode.argtypes = [bp, C.c_int, ip]
    lib.sv_v8_bits.argtypes = [bp, C.c_int, bp]
    lib.sv_v8a_new.restype = C.c_void_p
    lib.sv_v8a_new.argtypes = [ip, C.c_double, C.c_double]
    lib.sv_v8a_run.argtypes = [C.c_void_p, dp, dp, C.c_int]
    lib.sv_v8a_status.argtypes = [C.c_void_p]
    lib.sv_v8a_sel.argtypes = [C.c_void_p, ip]
    lib.sv_v8a_peer.argtypes = [C.c_void_p, ip]
    lib.sv_v8a_sent.argtypes = [C.c_void_p, ip]
    lib.sv_v8c_new.restype = C.c_void_p
    lib.sv_v8c_new.argtypes = [ip, C.c_long, C.c_double]
    lib.sv_v8c_run.argtypes = [C.c_void_p, dp, dp, C.c_int]
    lib.sv_v8c_status.argtypes = [C.c_void_p]
    lib.sv_v8c_sel.argtypes = [C.c_void_p, ip]
    lib.sv_v8c_peer.argtypes = [C.c_void_p, ip]
    lp = C.POINTER(C.c_long)
    for nm in ("info0", "info1c", "info1a"):
        getattr(lib, f"sv_{nm}_pack").argtypes = [ip, bp]
        getattr(lib, f"sv_{nm}_unpack").argtypes = [bp, ip]
    lib.sv_info_check.argtypes = [bp, C.c_int]
    lib.sv_info_tx_new.restype = C.c_void_p
    lib.sv_info_tx_new.argtypes = [C.c_double, C.c_double, C.c_double, bp, C.c_int, C.c_int]
    lib.sv_info_tx_run.argtypes = [C.c_void_p, dp, C.c_int]
    lib.sv_info_tx_done.argtypes = [C.c_void_p]
    lib.sv_info_rx_new.restype = C.c_void_p
    lib.sv_info_rx_new.argtypes = [C.c_double, C.c_double]
    lib.sv_info_rx_run.argtypes = [C.c_void_p, dp, C.c_int]
    lib.sv_info_rx_frames.argtypes = [C.c_void_p]
    lib.sv_info_rx_frame.argtypes = [C.c_void_p, bp]
    lib.sv_tone_tx_new.restype = C.c_void_p
    lib.sv_tone_tx_new.argtypes = [C.c_double] * 4
    lib.sv_tone_tx_run.argtypes = [C.c_void_p, dp, C.c_int, lp, C.c_int, C.c_long]
    lib.sv_tone_rx_new.restype = C.c_void_p
    lib.sv_tone_rx_new.argtypes = [C.c_double, C.c_double]
    lib.sv_tone_rx_run.argtypes = [C.c_void_p, dp, C.c_int]
    lib.sv_tone_rx_present.argtypes = [C.c_void_p]
    lib.sv_tone_rx_revs.argtypes = [C.c_void_p, lp, C.c_int]
    lib.sv_info0d_pack.argtypes = [ip, bp]
    lib.sv_info0d_unpack.argtypes = [bp, ip]
    lib.sv_p2_new.restype = C.c_void_p
    lib.sv_p2_new.argtypes = [C.c_int, C.c_int, ip, ip, C.c_double]
    lib.sv_p2_run.argtypes = [C.c_void_p, dp, dp, C.c_int]
    lib.sv_p2_info.argtypes = [C.c_void_p, lp, bp]
    lib.sv_sess_new.restype = C.c_void_p
    lib.sv_sess_new.argtypes = [C.c_int, ip, ip, ip, C.c_double, C.c_long]
    lib.sv_sess_run.argtypes = [C.c_void_p, dp, dp, C.c_int]
    lib.sv_sess_info.argtypes = [C.c_void_p, lp]
    lib.sv_p2_bits.argtypes = [C.c_void_p, C.c_int, bp]
    lib.sv_p2_probe_rx.restype = C.c_void_p
    lib.sv_p2_probe_rx.argtypes = [C.c_void_p]
    lib.sv_p2_set_uinfo.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_p2.restype = C.c_void_p
    lib.sv_sess_p2.argtypes = [C.c_void_p]
    lib.sv_sess_p3.restype = C.c_void_p
    lib.sv_sess_p3.argtypes = [C.c_void_p]
    lib.sv_sess_p3cfg.argtypes = [C.c_void_p, dp]
    lib.sv_info1av_pack.argtypes = [ip, bp]
    lib.sv_info1av_unpack.argtypes = [bp, ip]
    lib.sv_dil_pack.argtypes = [ip, bp, bp, bp]
    lib.sv_dil_parse.argtypes = [bp, C.c_int, ip, bp, bp]
    lib.sv_p3rx_new.restype = C.c_void_p
    lib.sv_p3rx_new.argtypes = [C.c_double, C.c_double, C.c_double]
    lib.sv_p3rx_run.argtypes = [C.c_void_p, dp, C.c_int]
    lib.sv_p3rx_info.argtypes = [C.c_void_p, lp, dp]
    lib.sv_p3rx_dil.argtypes = [C.c_void_p, ip, bp, bp]
    lib.sv_p3a_new.restype = C.c_void_p
    lib.sv_p3a_new.argtypes = [C.c_double, C.c_double, C.c_double, C.c_int, ip, bp, bp]
    lib.sv_p3a_run.argtypes = [C.c_void_p, dp, C.c_int]
    lib.sv_ucode_linear.argtypes = [C.c_int]
    lib.sv_jd_pack.argtypes = [ip, bp]
    lib.sv_jd_parse.argtypes = [bp, C.c_int, ip]
    lib.sv_p3d_new.restype = C.c_void_p
    lib.sv_p3d_new.argtypes = [C.c_double, C.c_double, C.c_int, C.c_long, C.c_double]
    lib.sv_p3d_run.argtypes = [C.c_void_p, dp, dp, C.c_int]
    lib.sv_p3d_info.argtypes = [C.c_void_p, lp, dp]
    lib.sv_p3d_rx.restype = C.c_void_p
    lib.sv_p3d_rx.argtypes = [C.c_void_p]
    lib.sv_p3a_cmd.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int]
    lib.sv_p3a_set_bits.argtypes = [C.c_void_p, C.c_int, bp, C.c_int]
    lib.sv_p3rx_bits.argtypes = [C.c_void_p, bp, C.c_int, lp]
    # phase 4
    for nm in ("sv_sess_p4", "sv_p34_new", "sv_p34_p3", "sv_p34_p4", "sv_p4d_rx", "sv_pe_new"):
        getattr(lib, nm).restype = C.c_void_p
    lib.sv_sess_p4.argtypes = [C.c_void_p]
    lib.sv_sess_p4_start.restype = C.c_long
    lib.sv_sess_p4_start.argtypes = [C.c_void_p]
    lib.sv_sess_set_up_max.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_set_info1_cap.argtypes = [C.c_void_p, C.c_int, C.c_int]
    lib.sv_sess_set_info1_carrier.argtypes = [C.c_void_p, C.c_int, C.c_int]
    lib.sv_sess_set_info1_pwr_red.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_set_info1_add_pwr_red.argtypes = [C.c_void_p, C.c_int]
    lib.sv_cp_pack.argtypes = [ip, bp, bp]
    lib.sv_cp_parse.argtypes = [bp, C.c_int, ip, bp]
    lib.sv_mp_pack.argtypes = [ip, bp, C.c_int]
    lib.sv_mp_parse.argtypes = [bp, C.c_int, ip]
    lib.sv_pe_new.argtypes = [C.c_int, C.c_int, C.c_int, bp, C.c_int, C.c_int, C.c_int, C.c_int]
    lib.sv_pe_reset.argtypes = [C.c_void_p]
    lib.sv_pe_run.argtypes = [C.c_void_p, bp, C.c_int, ip, ip, C.c_int]
    lib.sv_p34_new.argtypes = [C.c_double, C.c_double, C.c_int, C.c_long, C.c_double, C.c_int]
    lib.sv_p34_run.argtypes = [C.c_void_p, dp, dp, C.c_int]
    lib.sv_p34_p3.argtypes = [C.c_void_p]
    lib.sv_p34_p4.argtypes = [C.c_void_p]
    lib.sv_p34_p4_start.restype = C.c_long
    lib.sv_p34_p4_start.argtypes = [C.c_void_p]
    lib.sv_p4d_info.argtypes = [C.c_void_p, lp]
    lib.sv_p4d_cp.argtypes = [C.c_void_p, C.c_int, ip, bp]
    lib.sv_p4d_enc.argtypes = [C.c_void_p, ip]
    lib.sv_p4d_rx.argtypes = [C.c_void_p]
    lib.sv_sess_ec.argtypes = [C.c_void_p, dp]
    lib.sv_sess_use_ec.argtypes = [C.c_void_p, C.c_int]
    lib.sv_p34_ec.argtypes = [C.c_void_p, dp]
    lib.sv_p34_set_ec.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_set_cidx_rev.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_set_down_max.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_set_rd_ucode.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_set_rtrn2d.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_reneg.argtypes = [C.c_void_p]
    lib.sv_sess_reneg.restype = C.c_int
    lib.sv_sess_cleardown.argtypes = [C.c_void_p]
    lib.sv_sess_cleardown.restype = C.c_int
    lib.sv_sess_set_max_retrains.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_retrain.argtypes = [C.c_void_p]
    lib.sv_sess_retrain.restype = C.c_int
    lib.sv_sess_free.argtypes = [C.c_void_p]
    lib.sv_p2_retrain.argtypes = [C.c_void_p]
    lib.sv_tonea_new.restype = C.c_void_p
    lib.sv_tonea_new.argtypes = [C.c_double]
    lib.sv_tonea_run.restype = C.c_int
    lib.sv_tonea_run.argtypes = [C.c_void_p, dp, C.c_int, lp, C.c_int, dp]
    lib.sv_sess_write.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_sess_txq.argtypes = [C.c_void_p, lp]
    lib.sv_sess_set_v42.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_set_trn1d.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_set_trn2d.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_set_v42_monitor.argtypes = [C.c_void_p, C.c_int]
    lib.sv_p34_set_v42.argtypes = [C.c_void_p, C.c_int]
    lib.sv_p34_v42_inject.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_p34_v42_info.argtypes = [C.c_void_p, lp]
    lib.sv_sess_v42_info.argtypes = [C.c_void_p, lp]
    lib.sv_v42_new.restype = C.c_void_p
    lib.sv_v42bis_enc_new.restype = C.c_void_p
    lib.sv_v42bis_enc_new.argtypes = [C.c_int, C.c_int, C.c_int]
    lib.sv_v42bis_dec_new.restype = C.c_void_p
    lib.sv_v42bis_dec_new.argtypes = [C.c_int, C.c_int]
    lib.sv_v42bis_encode.argtypes = [C.c_void_p, bp, C.c_int, bp, C.c_int]
    lib.sv_v42bis_decode.argtypes = [C.c_void_p, bp, C.c_int, bp, C.c_int]
    lib.sv_v42bis_flush.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_v42bis_enc_info.argtypes = [C.c_void_p, lp]
    lib.sv_v42bis_dec_info.argtypes = [C.c_void_p, lp]
    lib.sv_v42_new.argtypes = [C.c_int]
    lib.sv_v42_free.argtypes = [C.c_void_p]
    lib.sv_v42_set_time.argtypes = [C.c_void_p, C.c_double]
    lib.sv_v42_tx_bits.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_v42_rx_bits.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_v42_write.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_v42_read.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_v42_queued.restype = C.c_long
    lib.sv_v42_queued.argtypes = [C.c_void_p]
    lib.sv_v42_disconnect.argtypes = [C.c_void_p]
    lib.sv_v42_set_comp.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int]
    lib.sv_v42_info.argtypes = [C.c_void_p, lp]
    lib.sv_v42_config.argtypes = [C.c_void_p, C.c_double, C.c_double, C.c_int, C.c_int, C.c_int]
    lib.sv_p34_write.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_p3rx_mse_all.restype = C.c_double
    lib.sv_p3rx_mse_all.argtypes = [C.c_void_p]
    lib.sv_probe_tx_new.restype = C.c_void_p
    lib.sv_probe_tx_new.argtypes = [C.c_double]
    lib.sv_probe_tx_run.argtypes = [C.c_void_p, dp, C.c_int, bp]
    lib.sv_probe_rx_new.restype = C.c_void_p
    lib.sv_probe_rx_new.argtypes = [C.c_double]
    lib.sv_probe_rx_run.argtypes = [C.c_void_p, dp, C.c_int]
    lib.sv_probe_rx_state.argtypes = [C.c_void_p, lp]
    lib.sv_probe_analyse.argtypes = [C.c_void_p, C.c_double, dp, ip]
    lib.sv_probe_info1.argtypes = [C.c_void_p, C.c_double, ip, bp]
    # upstream V.34 data receiver
    lib.sv_p4d_up_info.argtypes = [C.c_void_p, dp]
    lib.sv_p4d_read.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_p4d_up_bits.argtypes = [C.c_void_p, bp, C.c_long, lp]
    lib.sv_p4d_up_bits.restype = C.c_long
    lib.sv_p4d_set_up_mu.argtypes = [C.c_void_p, C.c_double]
    lib.sv_p3rx_guard_info.argtypes = [C.c_void_p, C.POINTER(C.c_long)]
    lib.sv_p4d_set_up_pll.argtypes = [C.c_void_p, C.c_double, C.c_double]
    lib.sv_v34tx_new.restype = C.c_void_p
    lib.sv_v34tx_new.argtypes = [C.c_int, C.c_int, C.c_int, C.c_int, ip, C.c_int, C.c_int]
    lib.sv_v34tx_frames.argtypes = [C.c_void_p, bp, C.c_long, C.c_int, dp]
    lib.sv_v34tx_frames.restype = C.c_long
    lib.sv_v34tx_params.argtypes = [C.c_void_p, lp]
    lib.sv_v34_conv_next.argtypes = [C.c_int, C.c_int, C.c_int]
    lib.sv_v34_conv_y0.argtypes = [C.c_int, C.c_int]
    lib.sv_v34rx_new.restype = C.c_void_p
    lib.sv_v34rx_new.argtypes = [C.c_int, C.c_int]
    lib.sv_v34rx_set_trellis.argtypes = [C.c_void_p, C.c_int]
    lib.sv_v34rx_run.argtypes = [C.c_void_p, dp, C.c_int, dp]
    lib.sv_v34rx_bits.argtypes = [C.c_void_p, bp, C.c_long]
    lib.sv_v34rx_bits.restype = C.c_long
    lib.sv_v34rx_params.argtypes = [C.c_void_p, lp]
    lib.sv_v34_shell_map.argtypes = [C.c_longlong, C.c_int, ip]
    lib.sv_v34_shell_unmap.argtypes = [ip, C.c_int]
    lib.sv_v34_shell_unmap.restype = C.c_longlong
    lib.sv_v34_quarter_label.argtypes = [C.c_int, C.c_int]
    lib.sv_v34_subset.argtypes = [C.c_int, C.c_int]
    lib.sv_sess_run_ref.argtypes = [C.c_void_p, dp, dp, dp, C.c_int]
    lib.sv_p3rx_ylog_enable.argtypes = [C.c_void_p, C.c_long]
    lib.sv_p4d_set_up_snr_floor.argtypes = [C.c_void_p, C.c_double]
    lib.sv_p3rx_ylog.argtypes = [C.c_void_p, dp, C.c_long, lp]
    lib.sv_p3rx_ylog.restype = C.c_long
    # V.34 phases 3-4 / data (v34p)
    lib.sv_v34p_new.restype = C.c_void_p
    lib.sv_v34p_new.argtypes = [C.c_int, C.c_int, C.c_double, C.c_int, C.c_double, C.c_double, C.c_long]
    lib.sv_v34p_free.argtypes = [C.c_void_p]
    lib.sv_p34_free.argtypes = [C.c_void_p]
    lib.sv_v34p_core.restype = C.c_void_p
    lib.sv_v34p_core.argtypes = [C.c_void_p]
    lib.sv_v34p_set_ec.argtypes = [C.c_void_p, C.c_int]
    lib.sv_v34p_run.argtypes = [C.c_void_p, dp, dp, C.c_int]
    lib.sv_v34p_info.argtypes = [C.c_void_p, lp]
    lib.sv_v34p_limits.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int]
    lib.sv_v34p_reneg.argtypes = [C.c_void_p]
    lib.sv_v34p_reneg.restype = C.c_int
    lib.sv_v34p_cleardown.argtypes = [C.c_void_p]
    lib.sv_v34p_cleardown.restype = C.c_int
    lib.sv_v34p_auto_up.argtypes = [C.c_void_p, C.c_int, C.c_int]
    lib.sv_sess_set_v34_auto.argtypes = [C.c_void_p, C.c_int]
    lib.sv_sess_set_client_v34.argtypes = [C.c_void_p, C.c_int]
    lib.sv_v34p_test_dgain.argtypes = [C.c_void_p, C.c_double]
    lib.sv_v34p_set_trn.argtypes = [C.c_void_p, C.c_int, C.c_int]
    lib.sv_v34p_enable_v42.argtypes = [C.c_void_p, C.c_int]
    lib.sv_v34p_write.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_v34p_read.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_v34p_bits.argtypes = [C.c_void_p, bp, C.c_long]
    lib.sv_v34p_bits.restype = C.c_long
    lib.sv_v34mp_pack.argtypes = [ip, bp]
    lib.sv_v34mp_parse.argtypes = [bp, C.c_int, ip]
    lib.sv_sess_v34.restype = C.c_void_p
    lib.sv_sess_v34.argtypes = [C.c_void_p]
    lib.sv_sess_v34_start.restype = C.c_long
    lib.sv_sess_v34_start.argtypes = [C.c_void_p]
    lib.sv_sess_read.argtypes = [C.c_void_p, bp, C.c_int]
    lib.sv_v34p_want16.argtypes = [C.c_void_p, C.c_int]
    lib.sv_v34p_slog_enable.argtypes = [C.c_void_p, C.c_long]
    lib.sv_v34p_slog.argtypes = [C.c_void_p, dp, bp, C.c_long]
    lib.sv_v34p_slog.restype = C.c_long
    return lib


lib = _load()


def _ptr(a):
    return a.ctypes.data_as(C.POINTER(C.c_double))


class AnsamTx:
    """Endpoint: transmits ANSam, ignores rx."""
    def __init__(self, amp=8000.0):
        self.h = lib.sv_ansam_tx_new(amp)

    def process(self, rx):
        out = np.zeros(len(rx))
        lib.sv_ansam_tx_run(self.h, _ptr(out), len(out))
        return out

    def __del__(self):
        lib.sv_free(self.h)


class AnsRx:
    """Endpoint: listens for ANS/ANSam, transmits silence."""
    def __init__(self):
        self.h = lib.sv_ans_rx_new()

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        lib.sv_ans_rx_run(self.h, _ptr(rx), len(rx))
        return np.zeros(len(rx))

    @property
    def detected(self):
        return bool(lib.sv_ans_rx_detected(self.h))

    def __del__(self):
        lib.sv_free(self.h)


class V21Tx:
    """Endpoint: sends `bits` as V.21 FSK (then marks), starting immediately."""
    def __init__(self, bits, high=False, amp=4000.0):
        self.bits = np.ascontiguousarray(bits, dtype=np.uint8)
        self.h = lib.sv_v21_tx_new(int(high), amp, self.bits.ctypes.data_as(C.POINTER(C.c_uint8)),
                                   len(self.bits))

    def process(self, rx):
        out = np.zeros(len(rx))
        lib.sv_v21_tx_run(self.h, _ptr(out), len(out))
        return out

    @property
    def sent(self):
        return lib.sv_v21_tx_pos(self.h)

    def __del__(self):
        lib.sv_free(self.h)


class V21Rx:
    """Endpoint: V.21 demodulator, silent transmitter."""
    def __init__(self, high=False, min_amp=250.0):
        self.h = lib.sv_v21_rx_new(int(high), min_amp)

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        lib.sv_v21_rx_run(self.h, _ptr(rx), len(rx))
        return np.zeros(len(rx))

    @property
    def bits(self):
        buf = (C.c_uint8 * 65536)()
        n = lib.sv_v21_rx_bits(self.h, buf, 65536)
        return np.frombuffer(buf, dtype=np.uint8)[:min(n, 65536)].copy()

    @property
    def carrier_events(self):
        return lib.sv_v21_rx_carrier_events(self.h)

    def __del__(self):
        lib.sv_free(self.h)


# ---------------------------------------------------------------- V.8
V8_FIELDS = ["callf", "modn", "has_prot", "lapm", "has_pcm", "pcm_analog", "pcm_digital", "pcm_v91",
             "has_access", "acc_call_cell", "acc_ans_cell", "acc_digital", "modn_octets"]
CALLF_DATA = 6
RUNNING, DONE, FAILED = 0, 1, 2


def items(*ns):
    return sum(1 << n for n in ns)


def menu(**kw):
    m = dict.fromkeys(V8_FIELDS, 0)
    m["callf"] = CALLF_DATA
    m.update(kw)
    return m


def _params(m):
    return (C.c_int * 13)(*[int(m.get(k, 0)) for k in V8_FIELDS])


def _menu_out(p):
    return dict(zip(V8_FIELDS, list(p)))


def menu_encode(m):
    buf = (C.c_uint8 * 32)()
    n = lib.sv_v8_menu_encode(_params(m), buf)
    return bytes(buf[:n])


def menu_decode(octets):
    arr = (C.c_uint8 * len(octets))(*octets)
    p = (C.c_int * 13)()
    lib.sv_v8_menu_decode(arr, len(octets), p)
    return _menu_out(p)


def sequence_bits(octets):
    arr = (C.c_uint8 * len(octets))(*octets)
    out = (C.c_uint8 * (20 + 10 * len(octets)))()
    n = lib.sv_v8_bits(arr, len(octets), out)
    return np.frombuffer(out, dtype=np.uint8)[:n].copy()


class V8Answer:
    """Server-side V.8 (answer DCE) as a harness endpoint."""
    def __init__(self, caps, ansam_amp=6000.0, fsk_amp=4000.0):
        self.h = lib.sv_v8a_new(_params(caps), ansam_amp, fsk_amp)

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        out = np.zeros(len(rx))
        lib.sv_v8a_run(self.h, _ptr(rx), _ptr(out), len(rx))
        return out

    @property
    def status(self):
        return lib.sv_v8a_status(self.h)

    @property
    def selected(self):
        item = C.c_int()
        pcm = lib.sv_v8a_sel(self.h, C.byref(item))
        return bool(pcm), item.value

    @property
    def peer(self):
        p = (C.c_int * 13)()
        lib.sv_v8a_peer(self.h, p)
        return _menu_out(p)

    @property
    def sent(self):
        p = (C.c_int * 13)()
        lib.sv_v8a_sent(self.h, p)
        return _menu_out(p)

    def __del__(self):
        lib.sv_free(self.h)


class V8Call:
    """Client-side V.8 (call DCE) as a harness endpoint."""
    def __init__(self, m, te=4000, fsk_amp=4000.0):
        self.h = lib.sv_v8c_new(_params(m), te, fsk_amp)

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        out = np.zeros(len(rx))
        lib.sv_v8c_run(self.h, _ptr(rx), _ptr(out), len(rx))
        return out

    @property
    def status(self):
        return lib.sv_v8c_status(self.h)

    @property
    def selected(self):
        item = C.c_int()
        pcm = lib.sv_v8c_sel(self.h, C.byref(item))
        return bool(pcm), item.value

    @property
    def peer(self):
        p = (C.c_int * 13)()
        lib.sv_v8c_peer(self.h, p)
        return _menu_out(p)

    def __del__(self):
        lib.sv_free(self.h)


# ---------------------------------------------------------------- V.34 INFO / tones
INFO0_FIELDS = ["sr2743", "sr2800", "sr3429", "lo3000", "hi3000", "lo3200", "hi3200", "allow3429",
                "pwr_reduce_ok", "max_sr_diff", "cme", "c1664", "clock_src", "ack"]
INFO1_COMMON = ["min_pwr_red", "add_pwr_red", "md_len", "freq_offset"]


def _bits_buf(n):
    return (C.c_uint8 * n)()


def info0_pack(**kw):
    v = dict.fromkeys(INFO0_FIELDS, 0)
    v.update(kw)
    buf = _bits_buf(49)
    lib.sv_info0_pack((C.c_int * 14)(*[v[k] for k in INFO0_FIELDS]), buf)
    return np.frombuffer(buf, dtype=np.uint8).copy()


def info0_unpack(bits):
    p = (C.c_int * 14)()
    lib.sv_info0_unpack(np.ascontiguousarray(bits, dtype=np.uint8).ctypes.data_as(C.POINTER(C.c_uint8)), p)
    return dict(zip(INFO0_FIELDS, list(p)))


def info1c_pack(rates, **kw):
    """rates: 6 tuples (hi_carrier, preemph, max_rate) for 2400, 2743, 2800, 3000, 3200, 3429."""
    v = dict.fromkeys(INFO1_COMMON, 0)
    v.update(kw)
    flat = [x for r in rates for x in r]
    buf = _bits_buf(109)
    lib.sv_info1c_pack((C.c_int * 22)(*[v[k] for k in INFO1_COMMON], *flat), buf)
    return np.frombuffer(buf, dtype=np.uint8).copy()


def info1c_unpack(bits):
    p = (C.c_int * 22)()
    lib.sv_info1c_unpack(np.ascontiguousarray(bits, dtype=np.uint8).ctypes.data_as(C.POINTER(C.c_uint8)), p)
    p = list(p)
    out = dict(zip(INFO1_COMMON, p[:4]))
    out["rates"] = [tuple(p[4 + 3 * i:7 + 3 * i]) for i in range(6)]
    return out


def info1a_pack(rate=(0, 0, 0), sr_a2c=0, sr_c2a=0, **kw):
    v = dict.fromkeys(INFO1_COMMON, 0)
    v.update(kw)
    buf = _bits_buf(70)
    lib.sv_info1a_pack((C.c_int * 9)(*[v[k] for k in INFO1_COMMON], *rate, sr_a2c, sr_c2a), buf)
    return np.frombuffer(buf, dtype=np.uint8).copy()


def info1a_unpack(bits):
    p = (C.c_int * 9)()
    lib.sv_info1a_unpack(np.ascontiguousarray(bits, dtype=np.uint8).ctypes.data_as(C.POINTER(C.c_uint8)), p)
    p = list(p)
    out = dict(zip(INFO1_COMMON, p[:4]))
    out.update(rate=tuple(p[4:7]), sr_a2c=p[7], sr_c2a=p[8])
    return out


def info_check(bits):
    b = np.ascontiguousarray(bits, dtype=np.uint8)
    return bool(lib.sv_info_check(b.ctypes.data_as(C.POINTER(C.c_uint8)), len(b)))


class InfoTx:
    """Endpoint: DPSK INFO sequence(s) at carrier fc. Silent before `start` samples."""
    def __init__(self, bits, fc, amp=4000.0, guard=0.0, repeat=1, start=0):
        self.bits = np.ascontiguousarray(bits, dtype=np.uint8)
        self.h = lib.sv_info_tx_new(fc, amp, guard, self.bits.ctypes.data_as(C.POINTER(C.c_uint8)),
                                    len(self.bits), repeat)
        self.start, self.n = start, 0

    def process(self, rx):
        out = np.zeros(len(rx))
        if self.n + len(rx) > self.start:
            buf = np.zeros(len(rx))
            lib.sv_info_tx_run(self.h, _ptr(buf), len(buf))
            out = buf if self.n >= self.start else np.where(np.arange(len(rx)) + self.n >= self.start, buf, 0.0)
        self.n += len(rx)
        return out

    @property
    def done(self):
        return bool(lib.sv_info_tx_done(self.h))

    def __del__(self):
        lib.sv_free(self.h)


class InfoRx:
    def __init__(self, fc, min_amp=200.0):
        self.h = lib.sv_info_rx_new(fc, min_amp)
        self.frames_seen = []
        self._last = 0

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        lib.sv_info_rx_run(self.h, _ptr(rx), len(rx))
        k = lib.sv_info_rx_frames(self.h)
        if k != self._last:
            buf = _bits_buf(109)
            n = lib.sv_info_rx_frame(self.h, buf)
            self.frames_seen.append(np.frombuffer(buf, dtype=np.uint8)[:n].copy())
            self._last = k
        return np.zeros(len(rx))

    @property
    def frames(self):
        return lib.sv_info_rx_frames(self.h)

    def __del__(self):
        lib.sv_free(self.h)


class ToneTx:
    """Endpoint: tone (+guard) with phase reversals at the given absolute sample indices."""
    def __init__(self, freq, amp=4000.0, guard_freq=0.0, guard_amp=0.0, reversals=(), start=0):
        self.h = lib.sv_tone_tx_new(freq, amp, guard_freq, guard_amp)
        self.rev = np.asarray(sorted(reversals), dtype=np.int64)
        self.start, self.n = start, 0

    def process(self, rx):
        buf = np.zeros(len(rx))
        rev = (C.c_long * max(len(self.rev), 1))(*self.rev.tolist())
        lib.sv_tone_tx_run(self.h, _ptr(buf), len(buf), rev, len(self.rev), self.n)
        mask = (np.arange(len(rx)) + self.n) >= self.start
        self.n += len(rx)
        return np.where(mask, buf, 0.0)

    def __del__(self):
        lib.sv_free(self.h)


class ToneRx:
    def __init__(self, freq, min_amp=200.0):
        self.h = lib.sv_tone_rx_new(freq, min_amp)

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        lib.sv_tone_rx_run(self.h, _ptr(rx), len(rx))
        return np.zeros(len(rx))

    @property
    def present(self):
        return bool(lib.sv_tone_rx_present(self.h))

    @property
    def reversals(self):
        buf = (C.c_long * 16)()
        n = lib.sv_tone_rx_revs(self.h, buf, 16)
        return list(buf[:min(n, 16)])

    def __del__(self):
        lib.sv_free(self.h)


# ---------------------------------------------------------------- V.90 INFO0d / phase 2
INFO0D_EXTRA = ["tx_pwr", "max_pwr", "pwr_at_codec", "alaw", "up3429"]


def info0d_pack(**kw):
    v = dict.fromkeys(INFO0_FIELDS + INFO0D_EXTRA, 0)
    v.update(kw)
    buf = _bits_buf(62)
    lib.sv_info0d_pack((C.c_int * 19)(*[v[k] for k in INFO0_FIELDS + INFO0D_EXTRA]), buf)
    return np.frombuffer(buf, dtype=np.uint8).copy()


def info0d_unpack(bits):
    p = (C.c_int * 19)()
    lib.sv_info0d_unpack(np.ascontiguousarray(bits, dtype=np.uint8).ctypes.data_as(C.POINTER(C.c_uint8)), p)
    return dict(zip(INFO0_FIELDS + INFO0D_EXTRA, list(p)))


P2_CALL, P2_ANSWER = 0, 1
P2_RUNNING, P2_RANGED, P2_FAILED, P2_DONE = 0, 1, 2, 3
DEFAULT_INFO0 = dict(sr2743=1, sr2800=1, sr3429=1, lo3000=1, hi3000=1, lo3200=1, hi3200=1,
                     allow3429=1, pwr_reduce_ok=1, max_sr_diff=5, c1664=1)
DEFAULT_INFO0D = dict(tx_pwr=3, max_pwr=12)


def _info0_params(info0):
    v = dict.fromkeys(INFO0_FIELDS, 0)
    v.update(DEFAULT_INFO0 if info0 is None else info0)
    return (C.c_int * 14)(*[int(v[k]) for k in INFO0_FIELDS])


def _d0_params(d0):
    v = dict.fromkeys(INFO0D_EXTRA, 0)
    v.update(DEFAULT_INFO0D if d0 is None else d0)
    return (C.c_int * 5)(*[int(v[k]) for k in INFO0D_EXTRA])


P2_STATUS = {0: "running", 1: "ranged", 2: "FAILED", 3: "DONE"}
# sv_sess_info: retrain_cause 1 = the client sent Tone A (we respond, V.90 9.5.1.2), 2 = we initiated one
# (9.5.1.1) after phase 2/3/4 failed with retrain_err (phase 4 error code, or -2 / -3 for phase 2 / 3)
SESS_INFO_KEYS = ["stage", "role", "v90", "status", "rtd", "p2_start", "recoveries",
                  "retrains", "retrain_cause", "retrain_err", "marks"]


def _p2_info(h):
    out = (C.c_long * 11)()
    bits = _bits_buf(109)
    n = lib.sv_p2_info(h, out, bits)
    keys = ["status", "rtd", "sent_frames", "peer_frames", "recoveries", "my_rev_at", "state",
            "peer1_frames", "info1_tries", "probe_ok", "probe_frames"]
    d = dict(zip(keys, list(out)))
    d["peer_bits"] = np.frombuffer(bits, dtype=np.uint8)[:n].copy()
    d["ranged"] = d["rtd"] >= 0 and d["status"] in (P2_RANGED, P2_DONE)
    return d


def _p2_bits(h, which):
    """which: 0 = peer INFO0, 1 = INFO1 we sent, 2 = INFO1 received."""
    bits = _bits_buf(109)
    n = lib.sv_p2_bits(h, which, bits)
    return np.frombuffer(bits, dtype=np.uint8)[:n].copy()


INFO1AV_FIELDS = ["md_len", "uinfo", "sr_a2c", "freq_offset"]


def info1av_pack(**kw):
    v = dict.fromkeys(INFO1AV_FIELDS, 0)
    v.update(kw)
    buf = _bits_buf(70)
    lib.sv_info1av_pack((C.c_int * 4)(*[v[k] for k in INFO1AV_FIELDS]), buf)
    return np.frombuffer(buf, dtype=np.uint8).copy()


def info1av_unpack(bits):
    """V.90 INFO1a (Table 10); 'mode' = bits 37:39 (6 = V.90)."""
    p = (C.c_int * 5)()
    lib.sv_info1av_unpack(np.ascontiguousarray(bits, dtype=np.uint8).ctypes.data_as(C.POINTER(C.c_uint8)), p)
    d = dict(zip(INFO1AV_FIELDS, list(p)[:4]))
    d["mode"] = p[4]
    return d


class Phase2:
    """Phase 2 INFO0 exchange + Tone A/B ranging. role P2_CALL also covers the V.90 digital modem."""
    def __init__(self, role, v90=False, info0=None, d0=None, amp=4000.0, start=0):
        self.h = lib.sv_p2_new(role, int(v90), _info0_params(info0), _d0_params(d0), amp)
        self.start, self.n = start, 0

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        out = np.zeros(len(rx))
        if self.n >= self.start:
            lib.sv_p2_run(self.h, _ptr(rx), _ptr(out), len(rx))
        self.n += len(rx)
        return out

    def info(self):
        return _p2_info(self.h)

    def bits(self, which):
        return _p2_bits(self.h, which)

    def probe(self):
        """Our analysis of the peer's L1/L2 (ProbeRx.analyse() dict)."""
        return ProbeRx.view(lib.sv_p2_probe_rx(self.h)).analyse()

    def set_uinfo(self, u):
        lib.sv_p2_set_uinfo(self.h, u)

    def retrain(self):
        """V.90 9.5: 70 ms of silence, then Tone B (call / digital) or Tone A (answer / analogue) and
        ranging again; INFO0 is not repeated"""
        lib.sv_p2_retrain(self.h)

    def __del__(self):
        lib.sv_free(self.h)


class ToneADetector:
    """Tone A retrain detector of phases 3 / 4 (tones.h tonea_det)."""
    def __init__(self, min_amp=200.0):
        self.h = lib.sv_tonea_new(float(min_amp))

    def run(self, x):
        """feed samples; returns the offsets (into x) where Tone A became present"""
        x = np.ascontiguousarray(x, dtype=np.float64)
        on = (C.c_long * 64)(); last = (C.c_double * 2)()
        k = lib.sv_tonea_run(self.h, _ptr(x), len(x), on, 64, last)
        self.frac, self.amp = last[0], last[1]
        return list(on[:min(k, 64)])

    def __del__(self):
        lib.sv_free(self.h)


class Session:
    """V.8 followed by phase 2 with a sample-exact hand-off. server=True is the V.8 answerer."""
    def __init__(self, server, m, info0=None, d0=None, amp=4000.0, te=4000):
        self.h = lib.sv_sess_new(int(server), _params(m), _info0_params(info0), _d0_params(d0), amp, te)

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        out = np.zeros(len(rx))
        lib.sv_sess_run(self.h, _ptr(rx), _ptr(out), len(rx))
        return out

    def info(self):
        out = (C.c_long * 11)()
        lib.sv_sess_info(self.h, out)
        d = dict(zip(SESS_INFO_KEYS, list(out)))
        d["ranged"] = d["stage"] in (1, 3, 4, 5) and d["rtd"] >= 0 and d["status"] in (P2_RANGED, P2_DONE)
        return d

    def p2_info(self):
        """Detailed phase 2 view (same keys as Phase2.info()); valid once stage >= 1."""
        return _p2_info(lib.sv_sess_p2(self.h))

    def p2_bits(self, which):
        return _p2_bits(lib.sv_sess_p2(self.h), which)

    def probe(self):
        return ProbeRx.view(lib.sv_p2_probe_rx(lib.sv_sess_p2(self.h))).analyse()

    def p3(self):
        """Phase 3 (digital side) view: P3D-like object sharing the session's memory."""
        v = P3D.__new__(P3D)
        v.h = lib.sv_sess_p3(self.h)
        v.rx = P3Rx.view(lib.sv_p3d_rx(v.h))
        return v

    def p4(self):
        """Phase 4 (digital side) view, valid once stage == 4."""
        return P4D.view(lib.sv_sess_p4(self.h))

    def p4_start(self):
        return lib.sv_sess_p4_start(self.h)

    def ec(self):
        """Echo canceller: bulk delay (samples, -1 = not trained), samples trained, ERLE in dB."""
        d = np.zeros(3)
        lib.sv_sess_ec(self.h, _ptr(d))
        return dict(delay=int(d[0]), trained=int(d[1]), erle_db=float(d[2]))

    def write(self, data):
        """Queue bytes for data mode (sent as async 8N1 characters). Returns how many were accepted."""
        b = (C.c_uint8 * len(data)).from_buffer_copy(bytes(data))
        return lib.sv_sess_write(self.h, b, len(data))

    def txq(self):
        o = (C.c_long * 2)(); lib.sv_sess_txq(self.h, o)
        return dict(queued=o[0], sent=o[1])

    def set_v42(self, on=True, comp=False):
        """V.42 in data mode (detection phase, LAPM, async fallback), comp: also V.42bis; before phase 4."""
        lib.sv_sess_set_v42(self.h, (2 if comp else 1) if on else 0)

    def set_trn1d(self, symbols):
        """Experiment: TRN1d length (2040 .. 32000 symbols at 8000/s)."""
        lib.sv_sess_set_trn1d(self.h, int(symbols))

    def set_trn2d(self, symbols):
        """Experiment: TRN2d length at start-up (2040 .. 15996 symbols; default 4080)."""
        lib.sv_sess_set_trn2d(self.h, int(symbols))

    def set_v42_monitor(self, on=True):
        """Replays: V.42 takes the client's I frames without checking its acknowledgements."""
        lib.sv_sess_set_v42_monitor(self.h, int(bool(on)))

    def v42_info(self):
        """V.42 state (None when off / before phase 4), see V42.info."""
        o = (C.c_long * 32)(); lib.sv_sess_v42_info(self.h, o)
        return None if o[0] < 0 else _v42_dict(o)

    def set_rtrn2d(self, n):
        """renegotiation TRN2d length in symbols (0 = default 2040, max 15996 = 2 s)"""
        lib.sv_sess_set_rtrn2d(self.h, int(n))

    def reneg(self):
        """start a rate renegotiation from our side (data mode only); True if requested"""
        return bool(lib.sv_sess_reneg(self.h))

    def cleardown(self):
        """V.34 data mode: clear the call down from our side (V.34 11.7); True if started"""
        return bool(lib.sv_sess_cleardown(self.h))

    def set_client_v34(self, mode=1):
        """client (V.90 analogue modem): answer INFO1d with a V.34 INFO1a = fall back to V.34 (9.2.2.1.9).
        mode 2 = test only: an invalid INFO1a (bits 37:39 = 7)"""
        lib.sv_sess_set_client_v34(self.h, int(mode))

    def set_max_retrains(self, n):
        """retrains in a row without reaching data mode before giving up (0 = never retrain; default 4)"""
        lib.sv_sess_set_max_retrains(self.h, int(n))

    def retrain(self):
        """initiate a retrain from our side (phases 3 / 4, V.90 9.5.1.1); True if requested"""
        return bool(lib.sv_sess_retrain(self.h))

    def set_rd_ucode(self, u):
        """Experiment: Ucode for Rd / Rt in renegotiation (0 = the spec's largest code per interval)."""
        lib.sv_sess_set_rd_ucode(self.h, int(u))

    def set_down_max(self, bps):
        """Cap the downstream rates enabled in Jd (bit/s, 0 = all up to 56 000)."""
        lib.sv_sess_set_down_max(self.h, int(bps))

    def set_cidx_rev(self, on):
        """Experiment: read the CP per-interval constellation indices in reverse interval order."""
        lib.sv_sess_set_cidx_rev(self.h, int(on))

    def use_ec(self, on):
        lib.sv_sess_use_ec(self.h, int(on))

    def process_ref(self, rx, ref):
        """Replay: like process(), with the recorded transmit signal as the echo canceller reference."""
        rx = np.ascontiguousarray(rx, dtype=np.float64); ref = np.ascontiguousarray(ref, dtype=np.float64)
        out = np.zeros(len(rx))
        lib.sv_sess_run_ref(self.h, _ptr(rx), _ptr(out), _ptr(ref), len(rx))
        return out

    def set_info1_cap(self, sidx, drn):
        """Experiment: cap the INFO1d projected rate of symbol rate sidx (0..5) at drn x 2400."""
        lib.sv_sess_set_info1_cap(self.h, int(sidx), int(drn))

    def set_info1_carrier(self, sidx, which):
        """Experiment: INFO1d carrier for symbol rate sidx (3 = 3000, 4 = 3200 baud): 0 auto, 1 low, 2 high."""
        lib.sv_sess_set_info1_carrier(self.h, int(sidx), int(which))

    def set_info1_pwr_red(self, db):
        """Experiment: INFO1d minimum power reduction (dB, 0-7) for the client's transmitter."""
        lib.sv_sess_set_info1_pwr_red(self.h, int(db))

    def set_info1_add_pwr_red(self, db):
        """Experiment: INFO1d bits 15:17, extra power reduction (dB, 0-7) we tolerate from the client
        (V.90 Table 10 Note 2: may give the client a faster downstream). Sent only if INFO0a allows it."""
        lib.sv_sess_set_info1_add_pwr_red(self.h, int(db))

    def set_v34_auto(self, on=True):
        """V.34 (33.6k client): renegotiate in data mode when its SNR allows another rate (default on)"""
        lib.sv_sess_set_v34_auto(self.h, int(on))

    def set_up_max(self, drn):
        """Max upstream rate offered in MP, in units of 2400 bit/s (default 12 = 28 800)."""
        lib.sv_sess_set_up_max(self.h, int(drn))

    def p3_config(self):
        d = np.zeros(4)
        lib.sv_sess_p3cfg(self.h, _ptr(d))
        return dict(S=d[0], fc=d[1], uinfo=int(d[2]), start=int(d[3]))

    def __del__(self):
        lib.sv_sess_free(self.h)


# ------------------------------------------------------------------ line probing L1/L2
PROBE_FREQ = [150, 300, 450, 600, 750, 1050, 1350, 1500, 1650, 1950, 2100,
              2250, 2550, 2700, 2850, 3000, 3150, 3300, 3450, 3600, 3750]
SYM_RATES = [2400, 2743, 2800, 3000, 3200, 3429]
PR_IDLE, PR_L1, PR_GAP, PR_L2, PR_END = range(5)


class ProbeTx:
    """L1/L2 generator. amp = single-tone amplitude at nominal power (L2 power = amp^2/2)."""
    def __init__(self, amp=4000.0):
        self.h = lib.sv_probe_tx_new(amp)

    def generate(self, n, l1=False):
        out = np.zeros(n)
        flags = np.full(n, 1 if l1 else 0, dtype=np.uint8)
        lib.sv_probe_tx_run(self.h, _ptr(out), n, flags.ctypes.data_as(C.POINTER(C.c_uint8)))
        return out


class ProbeRx:
    def __init__(self, min_pow=1e4):
        self.h = lib.sv_probe_rx_new(min_pow)

    @classmethod
    def view(cls, handle):
        """Wrap a probe_rx owned by another object (not freed here)."""
        r = cls.__new__(cls)
        r.h = handle
        return r

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        lib.sv_probe_rx_run(self.h, _ptr(rx), len(rx))
        return np.zeros(len(rx))

    def state(self):
        out = (C.c_long * 6)()
        lib.sv_probe_rx_state(self.h, out)
        return dict(zip(("state", "l1_at", "l2_at", "end_at", "n1", "n2"), list(out)))

    def analyse(self, gap_db=8.0):
        nt = len(PROBE_FREQ)
        d = np.zeros(3 + 2 * nt + 12)
        iv = (C.c_int * 27)()
        lib.sv_probe_analyse(self.h, gap_db, _ptr(d), iv)
        iv = list(iv)
        g = 3
        return dict(ok=bool(iv[0]), nframes=iv[1], from_l1=bool(iv[2]),
                    level_dbfs=d[0], freq_off=d[1], ppm=d[2],
                    gain_db=d[g:g + nt].copy(), snr_db=d[g + nt:g + 2 * nt].copy(),
                    snr_eq=d[g + 2 * nt:].reshape(6, 2).copy(),
                    rate=np.array(iv[3:15]).reshape(6, 2), preemph=np.array(iv[15:27]).reshape(6, 2))

    def info1(self, peer_info0=None, gap_db=8.0):
        """INFO1c/INFO1d bits (109) from this measurement; peer_info0 = INFO0a dict."""
        buf = _bits_buf(109)
        lib.sv_probe_info1(self.h, gap_db, _info0_params(peer_info0), buf)
        return np.frombuffer(buf, dtype=np.uint8).copy()


# ------------------------------------------------------------------ phase 3 (V.90 9.3)
P3RX_STATES = ["search", "S", "S-bar", "PP", "TRN", "Ja", "DONE"]
SYM_CARRIER_3200_LO = 3200 * 4 / 7


def _dil_args(d):
    p = (C.c_int * (19 + 255))()
    p[0], p[1], p[2] = d["n"], d["lsp"], d["ltp"]
    for i in range(8):
        p[3 + i], p[11 + i] = d["h"][i], d["ref"][i]
    for i, u in enumerate(d["ucode"]):
        p[19 + i] = u
    sp = (C.c_uint8 * 128)(*d["sp"]); tp = (C.c_uint8 * 128)(*d["tp"])
    return p, sp, tp


def _dil_out(p, sp, tp):
    n = p[0]
    return dict(n=n, lsp=p[1], ltp=p[2], h=list(p[3:11]), ref=list(p[11:19]), ucode=list(p[19:19 + n]),
                sp=list(sp[:p[1]]), tp=list(tp[:p[2]]))


def dil_pack(d):
    p, sp, tp = _dil_args(d)
    buf = _bits_buf(2700)
    n = lib.sv_dil_pack(p, sp, tp, buf)
    return np.frombuffer(buf, dtype=np.uint8)[:n].copy()


def dil_parse(bits):
    """-> (length, dict) ; length 0 = need more bits, -1 = invalid"""
    b = np.ascontiguousarray(bits, dtype=np.uint8)
    p = (C.c_int * (19 + 255))(); sp = (C.c_uint8 * 128)(); tp = (C.c_uint8 * 128)()
    r = lib.sv_dil_parse(b.ctypes.data_as(C.POINTER(C.c_uint8)), len(b), p, sp, tp)
    return r, (_dil_out(p, sp, tp) if r > 0 else None)


class P3Rx:
    """Digital-modem phase 3 receiver: analogue modem's S / S-bar / PP / TRN / Ja."""
    def __init__(self, S=3200.0, fc=SYM_CARRIER_3200_LO, min_pow=1e4):
        self.h = lib.sv_p3rx_new(S, fc, min_pow)

    @classmethod
    def view(cls, handle):
        r = cls.__new__(cls)
        r.h = handle
        return r

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        lib.sv_p3rx_run(self.h, _ptr(rx), len(rx))
        return np.zeros(len(rx))

    def info(self):
        out = (C.c_long * 9)(); d = np.zeros(2)
        lib.sv_p3rx_info(self.h, out, _ptr(d))
        keys = ["state", "s_at", "rev_at", "st", "trn0", "m", "ja_at", "dil_count", "nh"]
        r = dict(zip(keys, list(out)))
        r.update(pp_snr=d[0], snr=d[1])
        return r

    def dil(self):
        p = (C.c_int * (19 + 255))(); sp = (C.c_uint8 * 128)(); tp = (C.c_uint8 * 128)()
        lib.sv_p3rx_dil(self.h, p, sp, tp)
        return _dil_out(p, sp, tp)


class P3ATx:
    """Analogue-modem phase 3 transmitter (simulation): silence, S, S-bar, PP, TRN, then Ja until the
    first cmd(); then the queued commands (S, S-bar, SCR, silence), silence when the queue is empty."""
    def __init__(self, dil, S=3200.0, fc=SYM_CARRIER_3200_LO, amp=3000.0, ntrn=1024):
        p, sp, tp = _dil_args(dil)
        self.h = lib.sv_p3a_new(S, fc, amp, ntrn, p, sp, tp)

    def process(self, rx):
        out = np.zeros(len(rx))
        lib.sv_p3a_run(self.h, _ptr(out), len(rx))
        return out

    def cmd(self, kind, nsym, flush=False):
        lib.sv_p3a_cmd(self.h, kind, nsym, int(flush))

    def set_bits(self, slot, bits):
        """Bit pattern for cmd(P3A_BITS + slot, nsym): scrambled, differential 4-point."""
        b = np.ascontiguousarray(bits, dtype=np.uint8)
        lib.sv_p3a_set_bits(self.h, slot, b.ctypes.data_as(C.POINTER(C.c_uint8)), len(b))


P3A_SILENCE, P3A_S, P3A_SBAR, P3A_SCR, P3A_BITS = range(5)
P3D_STATES = ["rx", "wait", "Sd", "Sd-bar", "TRN1d", "Jd", "Jd'", "DIL", "DONE", "FAILED"]
JD_RATES = [28000 + i * 8000 / 6 for i in range(22)]


def ucode_linear(u):
    return lib.sv_ucode_linear(int(u))


def jd_pack(rates=(1 << 22) - 1, cp16=0, reneg16=0, lookahead=1):
    buf = _bits_buf(72)
    lib.sv_jd_pack((C.c_int * 4)(rates, cp16, reneg16, lookahead), buf)
    return np.frombuffer(buf, dtype=np.uint8).copy()


def jd_parse(bits):
    b = np.ascontiguousarray(bits, dtype=np.uint8)
    p = (C.c_int * 4)()
    r = lib.sv_jd_parse(b.ctypes.data_as(C.POINTER(C.c_uint8)), len(b), p)
    return r, (dict(rates=p[0], cp16=p[1], reneg16=p[2], lookahead=p[3]) if r > 0 else None)


class P3D:
    """Digital-modem phase 3: receives S..Ja, then sends Sd, Sd-bar, TRN1d, Jd, Jd', DIL (PCM)."""
    def __init__(self, uinfo, S=3200.0, fc=SYM_CARRIER_3200_LO, rtd=0, amp=4000.0):
        self.h = lib.sv_p3d_new(S, fc, uinfo, rtd, amp)
        self.rx = P3Rx.view(lib.sv_p3d_rx(self.h))

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        out = np.zeros(len(rx))
        lib.sv_p3d_run(self.h, _ptr(rx), _ptr(out), len(rx))
        return out

    def info(self):
        out = (C.c_long * 9)(); d = np.zeros(1)
        lib.sv_p3d_info(self.h, out, _ptr(d))
        keys = ["state", "n_s", "n_rev", "jd_sent", "dil_reps", "dil_syms", "rx_state", "dil_count", "trn1d_at"]
        r = dict(zip(keys, list(out)))
        r["scale"] = d[0]
        return r


def p3rx_bits(handle, maxbits=8000):
    """Newest decoded (descrambled) bits of a p3rx: (absolute index of the first, array)."""
    buf = _bits_buf(maxbits); base = C.c_long()
    n = lib.sv_p3rx_bits(handle, buf, maxbits, C.byref(base))
    return base.value, np.frombuffer(buf, dtype=np.uint8)[:n].copy()


# ------------------------------------------------------------------ phase 4
CP_KEYS = ["is_cp", "drn", "silence", "sr", "ack", "alaw", "rates", "ld", "rms", "a1", "a2", "b1", "b2",
           "c0", "c1", "c2", "c3", "c4", "c5", "codec_diff", "nconst"]
MP_KEYS = ["type", "drn", "trellis", "nonlin", "shaping", "ack", "rates"]
P4D_STATES = ["Ri", "Ri-bar", "TRN2d", "MP", "Ed", "B1d", "DATA", "FAILED", "Rd", "Rd-bar", "silence", "Rt", "Rt-bar"]
P4D_KEYS = ["state", "cpt_ok", "cp_ok", "mp_sent", "mpp_sent", "err", "cpt_at", "cp_at", "cpp_at", "e_at",
            "mp_at", "ed_at", "b1d_at", "data_at", "n", "k", "renegs", "rdbar_at", "rephase_x10"]


def _cp_out(p, masks):
    d = dict(zip(CP_KEYS, list(p)))
    d["cidx"] = [d.pop(f"c{i}") for i in range(6)]
    m = np.frombuffer(masks, dtype=np.uint8).reshape(12, 128)
    nsl = d["nconst"] * (2 if d["codec_diff"] else 1)
    d["consts"] = [[int(u) for u in np.nonzero(m[c])[0]] for c in range(nsl)]
    return d


def cp_pack(cp):
    """cp: dict as returned by cp_parse (consts = list of Ucode lists)."""
    v = dict(cp)
    for i in range(6):
        v[f"c{i}"] = cp["cidx"][i]
    p = (C.c_int * 21)(*[int(v.get(k, 0)) for k in CP_KEYS])
    masks = np.zeros((12, 128), np.uint8)
    for c, us in enumerate(cp["consts"]):
        masks[c, us] = 1
    buf = _bits_buf(2000)
    n = lib.sv_cp_pack(p, masks.ctypes.data_as(C.POINTER(C.c_uint8)), buf)
    return np.frombuffer(buf, dtype=np.uint8)[:n].copy()


def cp_parse(bits):
    """-> (length, dict); length 0 = need more bits, -1 = invalid"""
    b = np.ascontiguousarray(bits, dtype=np.uint8)
    p = (C.c_int * 21)(); masks = (C.c_uint8 * (12 * 128))()
    r = lib.sv_cp_parse(b.ctypes.data_as(C.POINTER(C.c_uint8)), len(b), p, masks)
    return r, (_cp_out(p, masks) if r > 0 else None)


def mp_pack(mp, D=0):
    h = list(mp.get("h", [0] * 6))
    p = (C.c_int * 13)(*([int(mp.get(k, 0)) for k in MP_KEYS] + h))
    buf = _bits_buf(256)
    n = lib.sv_mp_pack(p, buf, int(D))
    return np.frombuffer(buf, dtype=np.uint8)[:n].copy()


def mp_parse(bits):
    b = np.ascontiguousarray(bits, dtype=np.uint8)
    p = (C.c_int * 13)()
    r = lib.sv_mp_parse(b.ctypes.data_as(C.POINTER(C.c_uint8)), len(b), p)
    if r <= 0:
        return r, None
    d = dict(zip(MP_KEYS, list(p)[:7]))
    d["h"] = list(p)[7:]
    return r, d


class PcmEncoder:
    """V.90 5.4 encoder. consts: 6 lists of Ucodes (one per data frame interval)."""
    def __init__(self, K, Sr, ld, consts, a1=0, a2=0, b1=0, b2=0):
        m = np.zeros((6, 128), np.uint8)
        for i, us in enumerate(consts):
            m[i, us] = 1
        self.h = lib.sv_pe_new(K, Sr, ld, m.ctypes.data_as(C.POINTER(C.c_uint8)), a1, a2, b1, b2)
        if not self.h:
            raise ValueError("invalid encoder parameters")
        self.D = K + 6 - Sr

    def encode(self, bits, flush=True):
        """bits: multiple of D (scrambled). Returns (ucodes, signs) for the frames released."""
        b = np.ascontiguousarray(bits, dtype=np.uint8)
        nf = len(b) // self.D
        u = (C.c_int * (6 * nf + 64))(); s = (C.c_int * (6 * nf + 64))()
        k = lib.sv_pe_run(self.h, b.ctypes.data_as(C.POINTER(C.c_uint8)), nf, u, s, int(flush))
        return np.array(u[:6 * k]), np.array(s[:6 * k])

    def reset(self):
        lib.sv_pe_reset(self.h)

    def __del__(self):
        if getattr(self, "h", None):
            lib.sv_free(self.h)


class P4D:
    """Digital-modem phase 4 view (owned by a Session or P34D)."""
    @classmethod
    def view(cls, handle):
        v = cls.__new__(cls)
        v.h = handle
        v.rx = P3Rx.view(lib.sv_p4d_rx(handle))
        return v

    def info(self):
        out = (C.c_long * 19)()
        lib.sv_p4d_info(self.h, out)
        return dict(zip(P4D_KEYS, list(out)))

    def cp(self, which):
        """0 = the CPt in use, 1 = the latest CP; None if not received."""
        p = (C.c_int * 21)(); masks = (C.c_uint8 * (12 * 128))()
        return _cp_out(p, masks) if lib.sv_p4d_cp(self.h, which, p, masks) else None

    def enc(self):
        o = (C.c_int * 10)()
        lib.sv_p4d_enc(self.h, o)
        return dict(K=o[0], S=o[1], Sr=o[2], ld=o[3], M=list(o)[4:])

    def set_up_snr_floor(self, db):
        """the next renegotiation's MP measurement reads at least db (cleared when data mode resumes)"""
        lib.sv_p4d_set_up_snr_floor(self.h, float(db))

    def guard_info(self):
        """Upstream burst guard counters: bursts ridden through, tap rollbacks, give-ups (> 0.5 s), active now."""
        o = (C.c_long * 4)()
        lib.sv_p3rx_guard_info(self.rx.h, o)
        return dict(events=o[0], rollbacks=o[1], giveups=o[2], active=o[3])

    def up_info(self):
        """Upstream V.34 data receiver: rate, decision SNR, counters, mapping parameters."""
        d = np.zeros(len(UP_KEYS))
        lib.sv_p4d_up_info(self.h, _ptr(d))
        return dict(zip(UP_KEYS, [float(v) if k in ("snr", "gain", "mp_snr", "delay_ms") else int(v) for k, v in zip(UP_KEYS, d)]))

    def read(self, max_bytes=65536):
        """Async (V.14) characters decoded from the upstream data since the last read."""
        b = (C.c_uint8 * max_bytes)()
        n = lib.sv_p4d_read(self.h, b, max_bytes)
        return bytes(b[:n])

    def up_bits(self, max_bits=65536):
        """Newest decoded (descrambled) upstream bits and the absolute index of the first one."""
        b = (C.c_uint8 * max_bits)(); base = C.c_long()
        n = lib.sv_p4d_up_bits(self.h, b, max_bits, C.byref(base))
        return np.frombuffer(bytes(b[:n]), np.uint8), base.value

    def up_syms(self, max_syms=8192):
        """Newest received upstream points (complex, grid units) and the symbol index of the first."""
        d = np.zeros(2 * max_syms); base = C.c_long()
        lib.sv_p4d_up_syms.argtypes = [C.c_void_p, C.POINTER(C.c_double), C.c_long, C.POINTER(C.c_long)]
        lib.sv_p4d_up_syms.restype = C.c_long
        n = lib.sv_p4d_up_syms(self.h, _ptr(d), max_syms, C.byref(base))
        return d[0:2 * n:2] + 1j * d[1:2 * n:2], base.value

    def set_up_mu(self, mu):
        lib.sv_p4d_set_up_mu(self.h, float(mu))


UP_KEYS = ["on", "rate", "snr", "symbols", "bits", "chars", "framing", "bad_frames", "b", "K", "M", "L",
           "starts", "gain", "t_shifts", "mp_snr", "snr_cap", "delay_ms"]


class V34Rx:
    """Standalone V.34 data receiver (no precoding): feed 2D equaliser outputs."""
    def __init__(self, rate, sidx=4, trellis=16):
        self.h = lib.sv_v34rx_new(int(rate), int(sidx))
        if not self.h:
            raise ValueError("unsupported rate / symbol rate")
        lib.sv_v34rx_set_trellis(self.h, trellis)

    def params(self):
        o = (C.c_long * 13)()
        lib.sv_v34rx_params(self.h, o)
        p = dict(zip(["R", "J", "P", "N", "b", "r", "K", "M", "q", "L", "swp", "g", "e_avg"], list(o)))
        p["g"] /= 1000.0; p["e_avg"] /= 1000.0
        return p

    def run(self, y):
        """y: complex symbols in equaliser units (grid / g). Returns the tentative decisions."""
        y = np.asarray(y, complex)
        ri = np.ascontiguousarray(np.stack([y.real, y.imag], 1).ravel())
        ref = np.zeros_like(ri)
        lib.sv_v34rx_run(self.h, _ptr(ri), len(y), _ptr(ref))
        return ref[0::2] + 1j * ref[1::2]

    def bits(self, max_bits=1 << 16):
        b = (C.c_uint8 * max_bits)()
        n = lib.sv_v34rx_bits(self.h, b, max_bits)
        return np.frombuffer(bytes(b[:n]), np.uint8)

    def __del__(self):
        if getattr(self, "h", None):
            lib.sv_free(self.h)


class V34Tx:
    """Standalone V.34 data transmitter (clause 9): bits in, 2D symbols (grid units) out."""
    def __init__(self, rate, sidx=4, trellis=16, expanded=False, h=None, nonlin=False, answer=True):
        hp = (C.c_int * 6)(*[int(v) for v in h]) if h is not None else None
        self.h = lib.sv_v34tx_new(int(rate), int(sidx), int(trellis), int(expanded), hp, int(nonlin), int(answer))
        if not self.h:
            raise ValueError("unsupported V.34 transmitter parameters")

    def params(self):
        o = (C.c_long * 15)()
        lib.sv_v34tx_params(self.h, o)
        p = dict(zip(["R", "J", "P", "N", "b", "r", "K", "M", "q", "L", "swp", "w", "trellis", "g", "e_avg"], list(o)))
        p["g"] /= 1000.0; p["e_avg"] /= 1000.0
        return p

    def frames(self, bits, nframes):
        """Encode nframes mapping frames; returns (symbols, bits taken)."""
        b = np.ascontiguousarray(np.asarray(bits, np.uint8))
        out = np.zeros(16 * nframes)
        n = lib.sv_v34tx_frames(self.h, b.ctypes.data_as(C.POINTER(C.c_uint8)), len(b), int(nframes), _ptr(out))
        return out[0::2] + 1j * out[1::2], n

    def __del__(self):
        if getattr(self, "h", None):
            lib.sv_free(self.h)


def v34_conv_next(trellis, s, y):
    return lib.sv_v34_conv_next(int(trellis), int(s), int(y))


def v34_conv_y0(trellis, s):
    return lib.sv_v34_conv_y0(int(trellis), int(s))


def v34_shell_map(R0, M):
    r = (C.c_int * 8)()
    return list(r) if lib.sv_v34_shell_map(int(R0), int(M), r) else None


def v34_shell_unmap(ring, M):
    return lib.sv_v34_shell_unmap((C.c_int * 8)(*ring), int(M))


def v34_quarter_label(x, y):
    return lib.sv_v34_quarter_label(int(x), int(y))


def v34_subset(x, y):
    return lib.sv_v34_subset(int(x), int(y))


class P34D:
    """Digital-modem phase 3 then phase 4 (simulation endpoint)."""
    def __init__(self, uinfo, S=3200.0, fc=SYM_CARRIER_3200_LO, rtd=0, amp=4000.0, up_max=12):
        self.h = lib.sv_p34_new(S, fc, uinfo, rtd, amp, up_max)
        self.p3 = P3D.__new__(P3D)
        self.p3.h = lib.sv_p34_p3(self.h)
        self.p3.rx = P3Rx.view(lib.sv_p3d_rx(self.p3.h))
        self.p4 = P4D.view(lib.sv_p34_p4(self.h))

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        out = np.zeros(len(rx))
        lib.sv_p34_run(self.h, _ptr(rx), _ptr(out), len(rx))
        return out

    def p4_start(self):
        return lib.sv_p34_p4_start(self.h)

    def set_v42(self, on=True, comp=False): lib.sv_p34_set_v42(self.h, (2 if comp else 1) if on else 0)

    def v42_inject(self, bits):
        bits = np.asarray(bits, np.uint8)
        b = (C.c_uint8 * len(bits)).from_buffer_copy(bits.tobytes())
        lib.sv_p34_v42_inject(self.h, b, len(bits))

    def v42_info(self):
        o = (C.c_long * 32)(); lib.sv_p34_v42_info(self.h, o)
        return None if o[0] < 0 else _v42_dict(o)

    def write(self, data):
        b = (C.c_uint8 * len(data)).from_buffer_copy(bytes(data))
        return lib.sv_p34_write(self.h, b, len(data))

    def __del__(self):
        lib.sv_p34_free(self.h)


V42_PHASES = ("detect", "estab", "data", "async", "down")
V42_RELEASE = ("", "DISC received", "N400 retries", "DM", "FRMR", "establishment failed", "V.42bis C-ERROR")
_V42_KEYS = ("phase", "n401_tx", "n401_rx", "k_tx", "k_rx", "frames_ok", "frames_bad", "i_tx", "i_rx",
             "i_retx", "rej_tx", "rej_rx", "t401_exp", "seq_err", "bytes_in", "bytes_out", "rnr_rx",
             "bad_nr", "aborted", "released", "odp", "adp_reps", "detect_ms", "frames_tx",
             "comp_tx", "comp_rx", "n2", "n7", "coded_out", "coded_in", "enc_compressed", "enc_flushes")


def _v42_dict(o):
    d = dict(zip(_V42_KEYS, list(o)))
    d["phase"] = V42_PHASES[d["phase"]]
    d["released"] = V42_RELEASE[d["released"]] if 0 <= d["released"] < len(V42_RELEASE) else str(d["released"])
    return d


class V42:
    """A standalone V.42 entity over raw bit streams (tests: two back to back, or against spandsp)."""
    def __init__(self, originator, t400=0, t401=0, n400=0, want_n401=0, want_k=0, comp=False, max_n2=0, max_n7=0):
        self.h = lib.sv_v42_new(int(originator))
        lib.sv_v42_config(self.h, t400, t401, n400, want_n401, want_k)
        lib.sv_v42_set_comp(self.h, int(bool(comp)), max_n2, max_n7)

    def __del__(self):
        if getattr(self, "h", None):
            lib.sv_v42_free(self.h); self.h = None

    def set_time(self, t): lib.sv_v42_set_time(self.h, float(t))

    def tx_bits(self, n):
        b = (C.c_uint8 * n)(); lib.sv_v42_tx_bits(self.h, b, n)
        return np.frombuffer(bytes(b), np.uint8)

    def rx_bits(self, bits):
        bits = np.asarray(bits, np.uint8)
        b = (C.c_uint8 * len(bits)).from_buffer_copy(bits.tobytes())
        lib.sv_v42_rx_bits(self.h, b, len(bits))

    def write(self, data):
        b = (C.c_uint8 * len(data)).from_buffer_copy(bytes(data))
        return lib.sv_v42_write(self.h, b, len(data))

    def read(self, max_bytes=65536):
        b = (C.c_uint8 * max_bytes)(); n = lib.sv_v42_read(self.h, b, max_bytes)
        return bytes(b[:n])

    def queued(self): return lib.sv_v42_queued(self.h)
    def disconnect(self): lib.sv_v42_disconnect(self.h)

    def info(self):
        o = (C.c_long * 32)(); lib.sv_v42_info(self.h, o)
        return _v42_dict(o)


class V42bisEncoder:
    """Standalone V.42bis encoder. force: 0 = compressibility test, 1 = never compress, 2 = always."""
    def __init__(self, n2=512, n7=6, force=0):
        self.h = lib.sv_v42bis_enc_new(n2, n7, force)

    def __del__(self):
        if getattr(self, "h", None): lib.sv_free(self.h); self.h = None

    def encode(self, data):
        data = bytes(data)
        out = (C.c_uint8 * (2 * len(data) + 16))()
        n = lib.sv_v42bis_encode(self.h, (C.c_uint8 * max(1, len(data))).from_buffer_copy(data or b"\0"), len(data), out, len(out))
        return bytes(out[:n])

    def flush(self):
        out = (C.c_uint8 * 16)(); n = lib.sv_v42bis_flush(self.h, out, 16)
        return bytes(out[:n])

    def info(self):
        o = (C.c_long * 5)(); lib.sv_v42bis_enc_info(self.h, o)
        return dict(compressed=o[0], c2=o[1], ecm=o[2], etm=o[3], flushes=o[4])


class V42bisDecoder:
    def __init__(self, n2=512, n7=6):
        self.h, self.n7 = lib.sv_v42bis_dec_new(n2, n7), n7

    def __del__(self):
        if getattr(self, "h", None): lib.sv_free(self.h); self.h = None

    def decode(self, data):
        """bytes, or None on a C-ERROR."""
        data = bytes(data)
        out = (C.c_uint8 * (len(data) * 255 + 256))()
        n = lib.sv_v42bis_decode(self.h, (C.c_uint8 * max(1, len(data))).from_buffer_copy(data or b"\0"), len(data), out, len(out))
        return None if n < 0 else bytes(out[:n])

    def info(self):
        o = (C.c_long * 3)(); lib.sv_v42bis_dec_info(self.h, o)
        return dict(compressed=o[0], c2=o[1], error=o[2])


# ------------------------------------------------------------------ V.34 phases 3-4 / data (v34p)
V34P_CALL, V34P_ANSWER = 0, 1
V34T_STATES = ("SIL", "S", "SBAR", "PP", "TRN", "J", "WAIT", "S4", "SBAR4", "JP", "TRN4", "MP", "E", "B1",
               "DATA", "FAILED")
V34P_INFO_KEYS = ("tstate", "err", "n", "peer_j", "jp", "peer_mp", "peer_mpp", "peer_e", "mp_sent", "mpp_sent",
                  "rate_tx", "rate_rx", "up_on", "p4_at", "e_at", "b1_at", "data_at", "c16", "rx_state",
                  "snr_mp", "snr_now", "up_bits", "up_chars", "up_framing", "up_bad_frames", "peer_trellis",
                  "peer_nonlin", "peer_shaping", "peer_type", "mp_c2a", "mp_a2c", "peer_rates",
                  "sidx_tx", "sidx_rx", "fc_tx", "fc_rx", "rtd", "_r0", "sbar_wait", "rx_n_s",
                  "renegs", "reneg", "snr_data", "auto_up", "auto_done", "clear", "rx_dropouts", "acq_scale")
V34MP_KEYS = ("type", "c2a", "a2c", "aux", "trellis", "nonlin", "shaping", "ack", "rates", "asym")


def _v34p_info(h):
    o = (C.c_long * 48)()
    lib.sv_v34p_info(h, o)
    return v34p_info_dict(o)


def v34p_info_dict(o):
    """sv_v34p_info's 40 longs -> dict (also used for librtline's snapshot)"""
    d = dict(zip(V34P_INFO_KEYS, list(o)))
    d["state"] = V34T_STATES[d["tstate"]]
    d["snr_mp"] /= 100.0
    d["snr_now"] /= 100.0
    d["snr_data"] /= 100.0
    d["acq_scale"] /= 10000.0
    d["peer_c2a"], d["peer_a2c"] = d["peer_rates"] >> 8, d["peer_rates"] & 255
    d["fc_tx"] /= 10.0
    d["fc_rx"] /= 10.0
    return d


def v34mp_pack(h=None, **kw):
    f = [int(kw.get(k, 0)) for k in V34MP_KEYS] + [int(v) for v in (h or [0] * 6)]
    b = _bits_buf(188)
    n = lib.sv_v34mp_pack((C.c_int * 16)(*f), b)
    return np.array(b[:n], np.uint8)


def v34mp_parse(bits):
    bits = np.asarray(bits, np.uint8)
    b = (C.c_uint8 * len(bits)).from_buffer_copy(bits.tobytes())
    f = (C.c_int * 16)()
    r = lib.sv_v34mp_parse(b, len(bits), f)
    if r <= 0:
        return r, None
    d = dict(zip(V34MP_KEYS, list(f)[:10]))
    d["h"] = list(f)[10:]
    return r, d


class _V34PView:
    """read / write / info on a v34p owned by something else (sv_v34p or a Session)"""
    def __init__(self, core):
        self.core = core

    def info(self):
        return _v34p_info(self.core)

    def limits(self, max_tx=0, max_rx=0, c1664=True):
        lib.sv_v34p_limits(self.core, int(max_tx), int(max_rx), int(c1664))

    def set_trn(self, trn3=0, trn4=0):
        lib.sv_v34p_set_trn(self.core, int(trn3), int(trn4))

    def reneg(self):
        """data mode: start a rate renegotiation (V.34 11.6); True if started"""
        return bool(lib.sv_v34p_reneg(self.core))

    def cleardown(self):
        """data mode: start a cleardown (V.34 11.7); True if started"""
        return bool(lib.sv_v34p_cleardown(self.core))

    def auto_up(self, on=True, max_renegs=-1):
        """renegotiate up when the data-mode SNR supports a higher receive rate than phase 4 gave"""
        lib.sv_v34p_auto_up(self.core, int(on), int(max_renegs))

    def enable_v42(self, comp=False):
        lib.sv_v34p_enable_v42(self.core, int(comp))

    def write(self, data):
        b = (C.c_uint8 * max(1, len(data))).from_buffer_copy(bytes(data) or b"\0")
        return lib.sv_v34p_write(self.core, b, len(data))

    def read(self, max_bytes=65536):
        b = (C.c_uint8 * max_bytes)()
        n = lib.sv_v34p_read(self.core, b, max_bytes)
        return bytes(b[:n])

    def bits(self, max_bits=65536):
        b = (C.c_uint8 * max_bits)()
        n = lib.sv_v34p_bits(self.core, b, max_bits)
        return np.array(b[:n], np.uint8)


class V34P(_V34PView):
    """V.34 phases 3-4 and data mode, one role, with its own echo canceller (simulation endpoint).
    sidx 0..5 = 2400 2743 2800 3000 3200 3429 baud."""
    def __init__(self, role, sidx_tx=4, fc_tx=1829.0, sidx_rx=4, fc_rx=1829.0, amp=4000.0, rtd=0, ec=True):
        self.h = lib.sv_v34p_new(int(role), int(sidx_tx), float(fc_tx), int(sidx_rx), float(fc_rx), float(amp), int(rtd))
        super().__init__(lib.sv_v34p_core(self.h))
        lib.sv_v34p_set_ec(self.h, int(ec))

    def process(self, rx):
        rx = np.ascontiguousarray(rx, dtype=np.float64)
        out = np.zeros(len(rx))
        lib.sv_v34p_run(self.h, _ptr(rx), _ptr(out), len(rx))
        return out

    def want16(self, on=True):
        lib.sv_v34p_want16(self.h, int(on))

    def slog_enable(self, cap=200000):
        lib.sv_v34p_slog_enable(self.h, int(cap))

    def slog(self, max_n=200000):
        reim = np.zeros(2 * max_n)
        st = (C.c_uint8 * max_n)()
        n = lib.sv_v34p_slog(self.h, _ptr(reim), st, max_n)
        return reim[0:2 * n:2] + 1j * reim[1:2 * n:2], np.array(st[:n], np.uint8)

    def __del__(self):
        if getattr(self, "h", None):
            lib.sv_v34p_free(self.h)


def _sess_v34(self):
    """the session's V.34 phases 3-4 / data object (stage 5)"""
    return _V34PView(lib.sv_sess_v34(self.h))


def _sess_read(self, max_bytes=65536):
    b = (C.c_uint8 * max_bytes)()
    n = lib.sv_sess_read(self.h, b, max_bytes)
    return bytes(b[:n])


Session.v34 = _sess_v34
Session.read = _sess_read
