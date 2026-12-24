"""Tests of bin/userprefs.py.

Run: python3 -m unittest discover -s .github/scripts -p 'test_*.py'
"""

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "bin"))
import userprefs as up  # noqa: E402


def compiled_strings(prefs: dict) -> list:
    """Return what a C compiler makes of the string prefs."""
    body = "".join(f"dump({key});" for key in prefs)
    source = (
        "#include <stdio.h>\n"
        "static void dump(const char *s){for(;*s;s++)printf(\"%02x\",(unsigned char)*s);puts(\"\");}\n"
        f"int main(void){{{body}return 0;}}\n"
    )
    with tempfile.TemporaryDirectory() as tmp:
        header, src, exe = (Path(tmp) / n for n in ("prefs.h", "t.c", "t"))
        header.write_text(up.render_header(prefs), encoding="utf-8")
        src.write_text(source, encoding="utf-8")
        subprocess.run(
            ["cc", "-Werror", "-include", str(header), str(src), "-o", str(exe)],
            check=True,
        )
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
    return [bytes.fromhex(line).decode("utf-8") for line in out.stdout.splitlines()]


class Header(unittest.TestCase):
    def test_strings_reach_the_compiler_untouched(self):
        # Backticks and $() used to run in the shell of the build machine, and "$" cut passwords short.
        values = [
            "`touch /tmp/pwned`",
            "$(id)",
            "pa$$word'\"\\x",
            "what??/really",
            "José ñ 🦊1",
            "a\nb",
            "http://x//y",
            "",
        ]
        prefs = {f"USERPREFS_CHANNEL_{i}_NAME": v for i, v in enumerate(values)}
        self.assertEqual(compiled_strings(prefs), values)

    def test_a_name_made_of_digits_is_still_a_string(self):
        prefs = {
            "USERPREFS_CONFIG_OWNER_SHORT_NAME": "1234",
            "USERPREFS_NETWORK_WIFI_PSK": "0x12345678",
            "USERPREFS_MQTT_PASSWORD": "true",
            "USERPREFS_CONFIG_OWNER_LONG_NAME": "{hello}",
        }
        self.assertEqual(compiled_strings(prefs), list(prefs.values()))

    def test_numbers_enums_and_arrays_are_not_quoted(self):
        for value in ("-5", "869.618", "0x1F", "true", "{ 0x01, 0x02 }", "{}"):
            self.assertIn(
                f"#define USERPREFS_X {value}\n",
                up.render_header({"USERPREFS_X": value}),
            )
        self.assertIn(
            '#define USERPREFS_X "1.2.3"\n', up.render_header({"USERPREFS_X": "1.2.3"})
        )

    def test_code_in_a_key_or_an_array_is_refused(self):
        for prefs in (
            {"A B": "1"},
            {"A\n#include": "1"},
            {"USERPREFS_X": "{ 0x01 }; int evil(void)"},
            {"USERPREFS_X": "{ system }"},
        ):
            with self.assertRaises(ValueError, msg=prefs):
                up.render_header(prefs)

    def test_the_file_name_changes_with_the_content(self):
        a, b = (up.render_header({"USERPREFS_X": v}) for v in ("1", "2"))
        self.assertNotEqual(up.header_name(a), up.header_name(b))

    def test_every_text_option_of_the_web_page_is_a_string_key(self):
        manifest = json.loads(
            (ROOT / "custom_builder_web" / "options.manifest.json").read_text("utf-8")
        )
        for opt in manifest["options"]:
            self.assertEqual(
                bool(up.STRING_KEY.fullmatch(opt["key"])),
                opt["type"] == "string",
                opt["key"],
            )


class Jsonc(unittest.TestCase):
    def test_comments_go_and_slashes_inside_a_value_stay(self):
        text = '{\n// "A": "1",\n"B": "ab//cd\\"//e", // note "x"\n"C": "1"\n}'
        self.assertEqual(up.parse_jsonc(text), {"B": 'ab//cd"//e', "C": "1"})


class Utf8Cut(unittest.TestCase):
    def test_a_character_is_never_split(self):
        self.assertEqual(up.utf8_cut("JOSÉ", 4), "JOS")
        self.assertEqual(up.utf8_cut("José", 5), "José")
        self.assertEqual(up.utf8_cut("🦊a", 4), "🦊")


if __name__ == "__main__":
    unittest.main()
