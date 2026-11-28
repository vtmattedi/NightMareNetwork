import importlib.util
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "platformio" / "nm_ota_upload.py"


def load():
    spec = importlib.util.spec_from_file_location("nm_ota_upload", SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)          # outside SCons, Import("env") raises NameError and is skipped
    return mod


def test_command_line():
    mod = load()
    opts = {"custom_nm_ns": "turing", "custom_nm_board": "ESP32 DevKitC", "custom_nm_flags": "--allow-dirty"}
    cmd = mod.build_command(lambda k, d: opts.get(k, d), "esp32dev", "D:/proj", "kitchen", nm_ota="nm-ota",
                            environ={})
    assert "flash" in cmd and "turing" in cmd and "ESP32 DevKitC" in cmd and "kitchen" in cmd
    assert cmd.endswith('"$SOURCE" --allow-dirty') and "--project-dir" in cmd and "--env" in cmd


def test_requires_upload_port():
    import pytest
    mod = load()
    with pytest.raises(ValueError):
        mod.build_command(lambda k, d: d, "e", "p", "", nm_ota="nm-ota", environ={})
