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
    assert "/v/" not in flat and "/dl/LOOSE.VMI" in flat       # no VMUs: one list, as before
    assert "Dream<font color='#f0661c'>Dial</font> VMU Cloud" in flat and "/whole" in flat
    v = st.create_vmu("PSO - Hunter", "blue")
    sid = st.add(save(b"Char", 50), "PSO______SYS", WHEN, vmu=v)
    home = V.dc_page(st).decode("shift_jis")
    assert "href='/v/%s'" % v in home and "/pic/blue.gif" in home and "href='/v/'" in home
    assert "50 / 200 blocks" in home and "<td width='25' bgcolor='#2fa84f'" in home   # bar: 50/200 of 100 px
    assert "/dl/" not in home                                   # no saves (or icons) on the home page
    page = V.dc_vmu_page(st, v).decode("shift_jis")
    assert "/dl/%s.VMI" % sid in page and "<input type='hidden' name='to' value='%s'>" % v in page   # backs up into it
    assert "Other VMUs: <a href='/v/'>Unsorted</a>" in page
    assert V.dc_vmu_page(st, "nope") is None
    conf = V.dc_confirm_page(st, sid).decode("shift_jis")
    assert "value='%s'" % sid in conf and "action='/v/%s'" % v in conf
    name, _, data = st.export(sid.split("/")[1], "vmi", v)
    assert data[80:88].rstrip(b"\0").decode() == sid.split("/")[1]   # the VMI names its .VMS
    assert V.dc_pic("blue")[:3] == b"GIF" and V.dc_pic("../x") is None


def test_dreamcast_uploads_never_overwrite(tmp_path):
    st = V.VmuStore(str(tmp_path))
    v = st.create_vmu("Main")
    up = lambda name, data, game=False: {"vms": data, "vmu_name": name, "when": WHEN, "game": game, "protected": False}
    assert st.create_vmu  # noqa
    code, sid = V.dc_upload(st, up("SONIC2___S01", save(b"a", 3)), v)
    assert code == "ok" and sid.startswith(v + "/")
    assert V.dc_upload(st, up("SONIC2___S01", save(b"a", 3)), v) == ("same", None)    # same data: skipped
    code, sid = V.dc_upload(st, up("SONIC2___S01", save(b"b", 3)), v)
    assert code == "name" and "/" not in sid                                         # different data: Unsorted
    game = bytes(V.BLOCK) + save(b"g")
    assert V.dc_upload(st, up("CHAO", game, True), v)[0] == "ok"
    assert V.dc_upload(st, up("CHAO2", game, True), v)[0] == "game"
    st.edit_vmu(v, size=200)
    assert V.dc_upload(st, up("BIG", save(b"x", 199)), v)[0] == "full"
    assert V.dc_upload(st, up("LOST", save(b"x")), "gone-vmu")[0] == "gone"
    assert len(st.entries(v)) == 2 and len(st.entries()) == 4
    msg = V.dc_message("name", "SONIC2___S01", "Main")
    assert msg == "Main already has a save named SONIC2___S01, so this one went to Unsorted."
    assert V.dc_message("ok", "<script>", "Main") == "Backed up <script> to Main."   # escaped by _dc_message
    assert "&lt;script&gt;" in V._dc_message(msg + "<script>")
    assert V.dc_redirect(v, True, "ok", "A B") == "/whole?v=%s&m=ok&s=A%%20B" % v
    assert V.dc_redirect("", True, "ok", "A") == "/v/?m=ok&s=A"


def test_dreamcast_whole_vmu_pages(tmp_path):
    st = V.VmuStore(str(tmp_path))
    start = V.dc_whole_start(st).decode("shift_jis")
    assert "value='VMU 1'" in start and "already here" not in start        # no VMUs yet: only "new"
    v = st.create_vmu("PSO - Hunter", "white")
    start = V.dc_whole_start(st).decode("shift_jis")
    assert "<select" not in start and "type='radio'" not in start          # the DC's browser ignores what you pick
    assert "<td bgcolor='#f0661c'><a href='/whole?c=black'>" in start      # first colour not used yet
    assert "name='colour' value='black'" in start
    assert "<a href='/whole?v=%s'>PSO - Hunter</a>" % v in start
    start = V.dc_whole_start(st, "", "red").decode("shift_jis")             # clicked Red
    assert "<td bgcolor='#f0661c'><a href='/whole?c=red'>" in start and "name='colour' value='red'" in start
    st.add(save(b"Char", 2), "PSO______SYS", WHEN, vmu=v)
    page = V.dc_whole_page(st, v, "same", "PSO______SYS").decode("shift_jis")
    assert "name='to' value='%s'" % v in page and "name='w' value='1'" in page
    assert "1 save so far, 2 blocks" in page and "PSO______SYS is already here" in page
    assert "/icon/" not in page                                             # no icons, to stay quick
    assert V.dc_whole_page(st, "nope") is None


def test_whole_vmu_file_round_trip(tmp_path):
    st = V.VmuStore(str(tmp_path))
    vid = st.create_vmu("Main")
    game = bytes(V.BLOCK) + save(b"Mini game", 3)          # a game's header sits in its second block
    st.add(game, "CHAO", WHEN, game=True, vmu=vid)
    st.add(save(b"Save one", 10), "SONIC2___S01", WHEN, vmu=vid)
    st.add(save(b"Save two", 2), "PSO______SYS", WHEN, protected=True, vmu=vid)
    name, img = st.export_image(vid)
    assert name == "Main.bin" and len(img) == 128 * 1024
    got = {x["vmu_name"]: x for x in V.parse_vmu_image(img)}
    assert set(got) == {"CHAO", "SONIC2___S01", "PSO______SYS"}
    assert got["CHAO"]["game"] and got["CHAO"]["vms"] == game
    assert got["PSO______SYS"]["protected"] and got["SONIC2___S01"]["when"] == WHEN
    # the mini-game starts at block 0; data files sit at the top of the 200 blocks
    fat = struct.unpack_from("<256H", img, 254 * V.BLOCK)
    assert fat[0] == 1 and fat[199] != V.FAT_FREE and fat[200] == V.FAT_FREE
    assert sum(1 for x in fat[:200] if x == V.FAT_FREE) == 200 - 4 - 10 - 2
    # .dcm (byte-swapped) reads the same; importing makes a new VMU named after the file
    assert len(V.parse_vmu_image(V._swap32(img))) == 3
    nv, added, errors = st.import_image("vmu_save_A1.dcm", V._swap32(img))
    assert st.vmu_meta(nv)["name"] == "vmu save A1" and len(added) == 3 and not errors


def test_whole_vmu_file_limits(tmp_path):
    st = V.VmuStore(str(tmp_path))
    try:
        V.parse_vmu_image(bytes(1000))
        assert False
    except ValueError as e:
        assert "128 KB" in str(e)
    try:
        V.parse_vmu_image(bytes(128 * 1024))
        assert False
    except ValueError as e:
        assert "file system" in str(e)
    big = [{"vms": save(b"x", 100), "vmu_name": "A%d" % i, "when": WHEN, "game": False, "protected": False}
           for i in range(2)]
    img = V.make_vmu_image(big + [dict(big[0], vmu_name="B", vms=save(b"x", 20))])   # 220 blocks: unlocked
    assert struct.unpack_from("<H", img, 255 * V.BLOCK + 0x50)[0] == 241
    vid, added, _ = st.import_image("big.bin", img)
    assert st.vmu_meta(vid)["size"] == 241 and len(added) == 3
    try:
        V.make_vmu_image(big * 2)
        assert False
    except ValueError as e:
        assert "241" in str(e)
