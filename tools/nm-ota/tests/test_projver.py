import subprocess

import pytest

from nm_ota import gitver, projver, stamp
from nm_ota.errors import NmOtaError


def git(d, *args):
    subprocess.run(["git", "-C", str(d), "-c", "user.name=t", "-c", "user.email=t@t", *args], check=True,
                   capture_output=True)


@pytest.fixture
def repo(tmp_path, monkeypatch):
    for k in ("GIT_AUTHOR_NAME", "GIT_COMMITTER_NAME"):
        monkeypatch.setenv(k, "t")
    for k in ("GIT_AUTHOR_EMAIL", "GIT_COMMITTER_EMAIL"):
        monkeypatch.setenv(k, "t@t")
    d = tmp_path / "proj"
    d.mkdir()
    git(d, "init", "-q")
    (d / ".gitignore").write_text(".pio/\n")
    (d / "main.cpp").write_text("one\n")
    git(d, "add", "-A")
    git(d, "commit", "-qm", "first")
    return d


def test_every_edit_gets_its_own_version(repo):
    clean = gitver.describe_project(repo)[0]
    assert not clean.endswith("dirty") and ".dirty" not in clean
    (repo / "main.cpp").write_text("two\n")
    first, _, dirty = gitver.describe_project(repo)
    assert dirty and ".dirty." in first
    assert gitver.describe_project(repo)[0] == first          # same edits, same version
    (repo / "main.cpp").write_text("three\n")
    assert gitver.describe_project(repo)[0] != first
    assert gitver.parse_version(first)[0] == first
    assert len(first) <= 40


def test_a_new_file_makes_the_build_dirty(repo):
    (repo / "extra.cpp").write_text("new\n")
    version, _, dirty = gitver.describe_project(repo)
    assert dirty and ".dirty." in version


def test_bump_tags_a_clean_tree_only(repo):
    assert projver.bump(repo, "minor") == "v0.2.0"
    assert gitver.describe_project(repo)[0].startswith("0.2.0+0.g")
    assert projver.bumped((1, 2, 3, 9), "major") == (2, 0, 0)
    assert projver.bumped((1, 2, 3, 9), "patch") == (1, 2, 4)
    (repo / "main.cpp").write_text("edited\n")
    with pytest.raises(NmOtaError):
        projver.bump(repo, "patch")


def test_stamp_header_and_record(repo):
    build = repo / ".pio" / "build" / "e"
    out, version = stamp.write(repo, build)
    header = (out / stamp.HEADER).read_text()
    assert '#define NM_FIRMWARE_VERSION "%s"' % version in header
    assert stamp.read(build) == version
    before = (out / stamp.HEADER).stat().st_mtime_ns
    stamp.write(repo, build)
    assert (out / stamp.HEADER).stat().st_mtime_ns == before   # unchanged text is not rewritten
    assert stamp.read(repo) is None


def test_pack_takes_the_version_the_build_was_stamped_with(repo, tmp_path, monkeypatch):
    from nm_ota import keys, pack

    build = repo / ".pio" / "build" / "e"
    _, built = stamp.write(repo, build)
    firmware = build / "firmware.bin"
    firmware.write_bytes(bytes([0xE9]) + bytes(255))
    (repo / "main.cpp").write_text("edited after the build\n")
    monkeypatch.setattr(keys, "choose", lambda k: "t")
    monkeypatch.setattr(keys, "load_seed", lambda k: bytes(32))
    m, _, _ = pack.pack(firmware, chip="esp32", lib="x")
    assert m.version == built and not m.dirty
