# SPDX-License-Identifier: MPL-2.0
"""DreamDial phone adapter helpers: model detection, uptime parsing, and the phone-company guard."""
import importlib.util
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_spec = importlib.util.spec_from_file_location("dreamdial_ata", os.path.join(ROOT, "archive", "python-app", "dreamdial_ata.py"))
A = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(A)

ME = "10.0.0.183"


def test_profile_from_sip_server_header():
    assert A.profile_of("Cisco/SPA112-1.3.2(014)") == ("spa", "Cisco SPA112")
    assert A.profile_of("Linksys/SPA122-1.1.0") == ("spa", "Cisco SPA122")
    assert A.profile_of("Grandstream HT802 1.0.53.2") == (None, None)
    assert A.profile_of("") == (None, None)


def test_uptime():
    assert A.parse_uptime("3 days and 22:44:37") == ((3 * 24 + 22) * 60 + 44) * 60 + 37
    assert A.parse_uptime("1 day and 00:00:05") == 86405
    assert A.parse_uptime("0:00:41") == 41
    assert A.parse_uptime("") is None


def test_wanted_profile():
    p = A.wanted(2, ME, -6, "900")
    assert len(p) == 20
    assert p["Proxy_2_"] == ME and p["Register_2_"] == "No" and p["Modem_Line_2_"] == "Yes"
    assert p["FXS_Port_Output_Gain"] == "-6" and p["FXS_Port_Input_Gain"] == "0"
    assert p["FXS_Port_Impedance"] == "900"
    assert not any(k.endswith("_1_") for k in p)       # the other port is left alone


def test_factory_and_dreamdial_adapters_are_ours():
    factory = {"Register_1_": "Yes", "User_ID_1_": "", "Proxy_1_": "", "Register_2_": "Yes", "User_ID_2_": "",
               "Proxy_2_": "", "Provision_Enable": "Yes", "Profile_Rule": "/spa$PSN.cfg"}
    assert A.Spa.provider_use(factory, ME) is None
    ours = dict(factory, Register_1_="No", Proxy_1_=ME)
    assert A.Spa.provider_use(ours, ME) is None


def test_phone_company_adapter_is_refused():
    signed_in = {"Register_2_": "Yes", "User_ID_2_": "5145551234", "Proxy_2_": "voip.example.net"}
    assert "Phone 2" in A.Spa.provider_use(signed_in, ME)
    managed = {"Provision_Enable": "Yes", "Profile_Rule": "https://prov.example.net/spa$MA.cfg"}
    assert "managed remotely" in A.Spa.provider_use(managed, ME)
    managed_tagged = {"Provision_Enable": "Yes", "Profile_Rule": "[--key abc] http://prov.example.net/x.cfg"}
    assert A.Spa.provider_use(managed_tagged, ME)
    off = dict(managed, Provision_Enable="No")
    assert A.Spa.provider_use(off, ME) is None


def test_manual_steps_name_this_pc():
    steps = A.manual_steps(ME, -6, "600")
    assert any(ME in s for s in steps) and any("µ-law" in s for s in steps)


def test_port_count():
    assert A.ports_in({"Line_Enable_1_": "Yes", "Line_Enable_2_": "Yes", "Proxy_1_": ""}) == 2
    assert A.ports_in({"Line_Enable_1_": "Yes"}) == 1
    assert A.ports_in({"Line_Enable_4_": "No", "Line_Enable_1_": "Yes"}) == 4
    assert A.ports_in({"Proxy_1_": ""}) is None
    assert A.ports_in('<flat-profile><Line_Enable_1_ ua="na">Yes</Line_Enable_1_>'
                      '<Line_Enable_2_ ua="na">Yes</Line_Enable_2_></flat-profile>') == 2
    assert A.MODEL_PORTS["Cisco SPA112"] == 2
