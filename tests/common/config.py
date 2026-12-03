"""
Machine-specific bench configuration loader for ClearSound DAC test suites.

Copy `tests/bench_config.example.json` to `tests/bench_config.json` (gitignored)
and edit the ALSA/MIDI/DFU identifiers for your development machine.
You can also point `CSD_BENCH_CONFIG` at a custom JSON path.
"""
import json
import os

_TESTS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_LOCAL_CFG = os.path.join(_TESTS_DIR, "bench_config.json")
_EXAMPLE_CFG = os.path.join(_TESTS_DIR, "bench_config.example.json")

_DEFAULTS = {
    "dac_alsa": "hw:4,0",
    "mic_alsa": "plughw:3,0",
    "midi_dev": "/dev/snd/midiC4D0",
    "dfu_serial": "",
    "card_index": 4,
}


def load_bench_config():
    cfg = dict(_DEFAULTS)
    path = os.environ.get("CSD_BENCH_CONFIG") or (_LOCAL_CFG if os.path.exists(_LOCAL_CFG) else _EXAMPLE_CFG)
    if os.path.exists(path):
        with open(path, "r") as f:
            data = json.load(f)
        cfg.update(data)
    # Keep card_index consistent with dac_alsa if omitted
    if "card_index" not in cfg or cfg["card_index"] is None:
        dac = str(cfg["dac_alsa"])
        cfg["card_index"] = int(dac.split(":")[1].split(",")[0]) if ":" in dac else 0
    return cfg


def stream0_path(cfg=None):
    c = cfg or load_bench_config()
    return f"/proc/asound/card{c['card_index']}/stream0"
