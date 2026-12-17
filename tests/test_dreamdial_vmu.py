"""DreamDial VMU store: VMU folders, moving/copying saves and their rules, the Dreamcast page."""
import datetime as dt
import importlib.util
import json
import os
import struct

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_spec = importlib.util.spec_from_file_location("dreamdial_vmu", os.path.join(ROOT, "dreamdial", "dreamdial_vmu.py"))
V = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(V)

WHEN = dt.datetime(2026, 12, 16, 20, 0, 0)


def save(title=b"A save", blocks=1):
    h = bytearray(0x80)
    h[0:16] = title[:16].ljust(16)
    h[16:48] = title.ljust(32)
    struct.pack_into("<HHH", h, 0x40, 0, 0, 0)
    return bytes(h) + bytes(blocks * V.BLOCK - len(h))


def test_unsorted_is_the_top_folder(tmp_path):
    st = V.VmuStore(str(tmp_path))
    sid = st.add(save(), "PSO______SYS", WHEN)
    assert "/" not in sid
    o = st.overview()
    assert o["vmus"] == [] and [e["id"] for e in o["unsorted"]] == [sid]
    assert [e["id"] for e in o["saves"]] == [sid]          # the legacy app reads "saves"


def test_create_edit_and_list_vmus(tmp_path):
    st = V.VmuStore(str(tmp_path))
    b = st.create_vmu("PSO - Ranger", "red")
    a = st.create_vmu("PSO - Hunter", "blue")
    assert a == "PSO-Hunter" and os.path.isfile(tmp_path / a / "vmu.json")
    assert st.create_vmu("PSO - Hunter") == "PSO-Hunter-2"
    assert [m["name"] for m in st.vmus()] == ["PSO - Hunter", "PSO - Hunter", "PSO - Ranger"]
    assert st.edit_vmu(b, name="  Rangeré  two ", colour="green", size=0) is None
    m = st.vmu_meta(b)
    assert m == {"id": b, "name": "Ranger two", "colour": "green", "size": 0}
    assert st.edit_vmu(b, colour="purple") == "Unknown colour."
    assert st.edit_vmu(b, size=150) == "Unknown size."
    assert st.edit_vmu("nope") == "That VMU is gone."


def test_size_limit_blocks_shrinking_and_adding(tmp_path):
    st = V.VmuStore(str(tmp_path))
    v = st.create_vmu("Big")
    st.edit_vmu(v, size=0)
    st.add(save(blocks=150), "ONE", WHEN, vmu=v)
    st.add(save(blocks=80), "TWO", WHEN, vmu=v)
    assert "Move 30 blocks" in st.edit_vmu(v, size=200)
    assert st.edit_vmu(v, size=241) is None
    try:
        st.add(save(blocks=20), "THREE", WHEN, vmu=v)
        assert False, "should not fit"
    except ValueError as e:
        assert "doesn't fit" in str(e) and "11 free" in str(e)


def test_same_file_name_needs_replace(tmp_path):
    st = V.VmuStore(str(tmp_path))
    h, r = st.create_vmu("Hunter"), st.create_vmu("Ranger")
    old = st.add(save(b"old char"), "PSO______SYS", WHEN - dt.timedelta(days=2), vmu=r)
    new = st.add(save(b"new char"), "PSO______SYS", WHEN, vmu=h)
    got = st.transfer(new, r, "copy")
    assert got["clash"]["id"] == old
    assert len(st.entries(r)) == 1                         # nothing written yet
    got = st.transfer(new, r, "copy", replace=True)
    assert "id" in got
    es = st.entries(r)
    assert len(es) == 1 and es[0]["long"] == "new char"
    assert len(st.entries(h)) == 1                         # copy keeps the original


def test_move_and_unsorted_takes_duplicates(tmp_path):
    st = V.VmuStore(str(tmp_path))
    h = st.create_vmu("Hunter")
    a = st.add(save(), "PSO______SYS", WHEN, vmu=h)
    st.add(save(), "PSO______SYS", WHEN)                    # same name already in Unsorted
    got = st.transfer(a, "", "move")
    assert "id" in got and st.entries(h) == []
    assert len(st.entries()) == 2                          # Unsorted holds both


def test_one_mini_game_per_vmu(tmp_path):
    st = V.VmuStore(str(tmp_path))
    v = st.create_vmu("Games")
    st.add(save(), "CHAO", WHEN, game=True, vmu=v)
    g = st.add(save(), "OTHERGAME", WHEN, game=True)
    got = st.transfer(g, v, "move")
    assert "mini-game" in got["error"]
    assert len(st.entries()) == 1                          # not moved


def test_remove_vmu_moves_saves_to_unsorted(tmp_path):
    st = V.VmuStore(str(tmp_path))
    v = st.create_vmu("Old")
    st.add(save(), "PSO______SYS", WHEN, vmu=v)
    st.add(save(), "PSO______SYS", WHEN)
    assert st.remove_vmu(v)
    assert st.vmus() == [] and not os.path.exists(tmp_path / v)
    assert len(st.entries()) == 2
    assert not st.remove_vmu(v)


def test_import_into_vmu_reports_clashes(tmp_path):
    st = V.VmuStore(str(tmp_path))
    v = st.create_vmu("Main")
    dci = V.make_dci(save(), "JETSETRADIO", WHEN)
    added, errors = st.import_files([("a.DCI", dci)], v)
    assert len(added) == 1 and added[0].startswith(v + "/") and not errors
    added, errors = st.import_files([("b.DCI", dci)], v)
    assert not added and "already has a save named JETSETRADIO" in errors[0]


def test_ids_and_bad_input(tmp_path):
    assert V.split_id("STEM") == ("", "STEM")
    assert V.split_id("Main/STEM") == ("Main", "STEM")
    for bad in ("", "../x", "a/b/c", "a/", "/b", "a b"):
        assert V.split_id(bad) == (None, None)
    st = V.VmuStore(str(tmp_path))
    assert st.transfer("../etc", "", "move") == {"error": "Bad request."}
    assert st.transfer("X", "nope", "move") == {"error": "That VMU is gone."}
    assert st.create_vmu("../../evil") == "evil"
    assert os.path.isdir(tmp_path / "evil")


def test_dreamcast_page(tmp_path):
    st = V.VmuStore(str(tmp_path))
    st.add(save(b"Loose"), "LOOSE", WHEN)
    flat = V.dc_page(st).decode("shift_jis")
    assert "Unsorted" not in flat                          # no VMUs: the page as before
    v = st.create_vmu("PSO - Hunter")
    sid = st.add(save(b"Char"), "PSO______SYS", WHEN, vmu=v)
    page = V.dc_page(st).decode("shift_jis")
    assert page.index("PSO - Hunter") < page.index("Unsorted")
    assert "/dl/%s.VMI" % sid in page and "2 saves, 2 blocks" in page
    conf = V.dc_confirm_page(st, sid).decode("shift_jis")
    assert "value='%s'" % sid in conf
    name, _, data = st.export(sid.split("/")[1], "vmi", v)
    assert data[80:88].rstrip(b"\0").decode() == sid.split("/")[1]   # the VMI names its .VMS
