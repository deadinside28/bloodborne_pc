import json
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest.mock import MagicMock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "launcher"))

if "gi" not in sys.modules:
    gi_stub = types.ModuleType("gi")
    gi_stub.require_version = lambda *a, **kw: None
    gi_repo = types.ModuleType("gi.repository")
    for _mod in ("Adw", "Gio", "GLib", "Gtk"):
        setattr(gi_repo, _mod, MagicMock())
    gi_stub.repository = gi_repo
    sys.modules["gi"] = gi_stub
    sys.modules["gi.repository"] = gi_repo

import bbport_launcher_common as common


class LauncherCleanupTests(unittest.TestCase):
    def test_contributors_parsed_from_header_and_fallback(self):
        entries = common.load_contributors(ROOT)
        self.assertGreaterEqual(len(entries), 50)
        self.assertEqual(entries[0]["handle"], "deadinside28")
        with tempfile.TemporaryDirectory() as tmp:
            fallback = common.load_contributors(Path(tmp))
            self.assertGreaterEqual(len(fallback), 3)
            self.assertEqual(fallback[0]["handle"], "deadinside28")

    def test_shader_precompile_gpl_env_mapping(self):
        base = dict(common.DEFAULTS)
        self.assertEqual(base.get("shader_precompile_gpl"), "sync")
        env_default = common.game_environment(base)
        self.assertEqual(env_default.get("BB_SHADER_PRECOMPILE_GPL"), "1")
        self.assertEqual(env_default.get("BB_SHADER_PRECOMPILE_SYNC"), "1")

        env_async = common.game_environment({**base, "shader_precompile_gpl": "async"})
        self.assertEqual(env_async.get("BB_SHADER_PRECOMPILE_GPL"), "1")
        self.assertEqual(env_async.get("BB_SHADER_PRECOMPILE_SYNC"), "0")

        env_sync = common.game_environment({**base, "shader_precompile_gpl": "sync"})
        self.assertEqual(env_sync.get("BB_SHADER_PRECOMPILE_GPL"), "1")
        self.assertEqual(env_sync.get("BB_SHADER_PRECOMPILE_SYNC"), "1")

        env_off = common.game_environment({**base, "shader_precompile_gpl": "off"})
        self.assertEqual(env_off.get("BB_SHADER_PRECOMPILE_GPL"), "0")

        env_override = common.game_environment({
            **base,
            "shader_precompile_gpl": "off",
            "extra_env": "BB_SHADER_PRECOMPILE_GPL=1 BB_SHADER_PRECOMPILE_SYNC=1",
        })
        self.assertEqual(env_override.get("BB_SHADER_PRECOMPILE_GPL"), "1")
        self.assertEqual(env_override.get("BB_SHADER_PRECOMPILE_SYNC"), "1")

    def test_draw_pipe_removed_from_schema_but_old_settings_supported(self):
        schema = json.loads((ROOT / "launcher" / "settings_schema.json").read_text(encoding="utf-8"))
        keys = []
        for sec in schema["sections"]:
            for grp in sec.get("groups", []):
                for item in grp.get("items", []):
                    keys.append((sec["id"], grp["title"].get("ru"), item.get("key")))
            for item in sec.get("items", []):
                keys.append((sec["id"], None, item.get("key")))
        self.assertFalse(any(k == "draw_pipe" for _, _, k in keys))

        env_old = common.game_environment({**common.DEFAULTS, "draw_pipe": "1"})
        self.assertEqual(env_old.get("BB_DRAW_PIPE"), "1")

    def test_schema_layout_and_about_section(self):
        schema = json.loads((ROOT / "launcher" / "settings_schema.json").read_text(encoding="utf-8"))
        sec_ids = [s["id"] for s in schema["sections"]]
        self.assertIn("about", sec_ids)
        self.assertEqual(sec_ids[-1], "about")

        loc = {}
        for sec in schema["sections"]:
            for grp in sec.get("groups", []):
                for item in grp.get("items", []):
                    if "key" in item:
                        loc[item["key"]] = (sec["id"], grp["title"].get("ru"))

        self.assertEqual(loc["skip_intro"][0], "game")
        self.assertEqual(loc["debug_camera"], ("developer", "Отладка игры"))
        self.assertEqual(loc["debug_menu"], ("developer", "Отладка игры"))
        self.assertEqual(loc["show_fps"], ("performance", "Мониторинг"))
        self.assertEqual(loc["mangohud"], ("performance", "Мониторинг"))
        self.assertEqual(loc["shader_precompile_gpl"], ("performance", "Шейдеры"))


if __name__ == "__main__":
    unittest.main()
