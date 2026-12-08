import pytest

from nm_ota import cli, gitver, keys, nmfw
from nm_ota import manifest as mf
from nm_ota import pack as packer
from nm_ota.errors import NmOtaError


def test_parse_version():
    assert gitver.parse_version("1.2.0+14.gabc1234") == ("1.2.0+14.gabc1234", (1, 2, 0, 14), False)
    assert gitver.parse_version("1.2.0+15.gabc1234.dirty")[2] is True
    with pytest.raises(NmOtaError):
        gitver.parse_version("1.2")


def test_describe_tag_commits_and_dirty(project):
    d, fw, git = project
    v, order, dirty = gitver.describe_project(d)
    assert v.startswith("1.2.0+1.g") and order == (1, 2, 0, 1) and not dirty
    (d / "x.txt").write_text("changed")
    v, order, dirty = gitver.describe_project(d)
    assert v.endswith(".dirty") and dirty and order == (1, 2, 0, 1)
    git("tag", "v1.3.0")
    git("commit", "-q", "-am", "three")
    git("tag", "v1.4.0")
    assert gitver.describe_project(d)[:2] == ("1.4.0+0.g" + gitver.describe_project(d)[0][-7:], (1, 4, 0, 0))


def test_describe_without_tag(tmp_path, project):
    d, fw, git = project
    git("tag", "-d", "v1.2.0")
    v, order, dirty = gitver.describe_project(d)
    assert v.startswith("0.1.0+2.g") and order == (0, 1, 0, 2) and not dirty


def test_pack_signs_and_reads_chip_and_board(project, signing):
    d, fw, git = project
    m, wire, binary = packer.pack(fw)
    assert m.chip == "esp32" and m.board == "ESP32 DevKitC" and m.size == len(binary)
    assert m.version.startswith("1.2.0+1.g") and m.key_id == "nm-test"
    parsed, _ = mf.parse(wire)
    assert parsed.sha256 == mf.sha256(binary)
    assert mf.verify(wire, signing[1])


def test_board_option_and_missing_board(project, signing):
    d, fw, git = project
    m, *_ = packer.pack(fw, board="Other Board")
    assert m.board == "Other Board"
    (d / "platformio.ini").write_text("[env:esp32dev]\nboard = esp32dev\n")
    lines = []
    m, *_ = packer.pack(fw, log=lines.append)
    assert m.board == "esp32" and not any("board" in l for l in lines)   # the label defaults to the chip, quietly


def test_common_env_section_and_interpolation(project, signing):
    d, fw, git = project
    (d / "platformio.ini").write_text("[env]\ncustom_nm_board = Shared Board\n[env:esp32dev]\nboard = esp32dev\n")
    assert packer.pack(fw)[0].board == "Shared Board"
    (d / "platformio.ini").write_text("[env:esp32dev]\ncustom_nm_board = ${common.board}\n")
    with pytest.raises(NmOtaError, match="interpolation"):
        packer.pack(fw)


def test_pack_rejects_non_image(tmp_path, signing):
    bad = tmp_path / "bad.bin"
    bad.write_bytes(b"\x00" * 100)
    with pytest.raises(NmOtaError, match="0xE9"):
        packer.pack(bad, board="b", version="1.0.0+0.gabc1234")


def test_lib_from_directory(project, signing, tmp_path):
    d, fw, git = project
    lib = tmp_path / "lib"
    lib.mkdir()
    (lib / "library.json").write_text('{"version": "1.0.0-alpha.2"}')
    m, *_ = packer.pack(fw, lib_dir=lib)
    assert m.lib == "v1.0.0-alpha.2"


def test_cli_pack_writes_nmfw(project, signing, capsys):
    d, fw, git = project
    assert cli.main(["pack", str(fw)]) == 0
    out = fw.with_suffix(".nmfw")
    m, wire, binary = nmfw.load(out.read_bytes())
    assert binary == fw.read_bytes() and m.board == "ESP32 DevKitC"
    assert "wrote" in capsys.readouterr().out


def test_keygen_never_prints_private_key(home, capsys):
    assert cli.main(["keygen", "--key-id", "nm-2026"]) == 0
    out = capsys.readouterr().out
    seed = keys.load_seed("nm-2026").hex()
    assert seed not in out
    pub = mf.public_key(keys.load_seed("nm-2026")).hex()
    assert '{"nm-2026", "%s"},' % pub in out
    assert str(home) in out and cli.main(["keygen", "--key-id", "nm-2026"]) == 1   # no overwrite
