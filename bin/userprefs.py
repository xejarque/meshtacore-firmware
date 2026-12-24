"""userPrefs.jsonc helpers shared by bin/platformio-custom.py and .github/scripts/generate_custom_userprefs.py.

The values can come from a public build request, so they must never reach the compiler's command line: SCons runs it
through a shell. They are written to a header instead, which every source file of src/ gets with -include.
"""

import hashlib
import json
import re

# Always text, whatever the value looks like: a node called "1234" is a name, not a number.
STRING_KEY = re.compile(
    r"USERPREFS_("
    r"CONFIG_OWNER_(LONG|SHORT)_NAME|CHANNEL_\d+_NAME|NETWORK_WIFI_(SSID|PSK)"
    r"|MQTT_(ADDRESS|USERNAME|PASSWORD|ROOT_TOPIC)|TZ_STRING"
    r"|MESHCORE_(REGIONS_DEF|HOME_REGION|DEFAULT_REGION)|NEXUS_PPING_TRIGGER"
    r"|MESH_BEACON_(MESSAGE|OFFER_CHANNEL_NAME|ON_CHANNEL_NAME)"
    r"|OTA_PSK|RINGTONE_RTTTL|CANNED_MESSAGES|OEM_TEXT)"
)
MACRO_NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
RAW_VALUE = re.compile(
    r"-?(\d+(\.\d*)?|\.\d+)|0[xX][0-9a-fA-F]+|true|false|meshtastic_[A-Za-z0-9_]+",
    re.ASCII,
)
BYTE_ARRAY = re.compile(r"\{[0-9a-fA-FxX,\s]*\}", re.ASCII)
JSON_STRING_OR_COMMENT = re.compile(r'"(?:\\.|[^"\\])*"|//[^\n]*')


def parse_jsonc(text: str) -> dict:
    """JSON with // comments; a // inside a string (a URL, a password) is part of the value."""
    return json.loads(
        JSON_STRING_OR_COMMENT.sub(
            lambda m: m.group(0) if m.group(0).startswith('"') else "", text
        )
    )


def utf8_cut(text: str, max_bytes: int) -> str:
    """The longest prefix of text that fits in max_bytes of UTF-8 without splitting a character."""
    return text.encode("utf-8")[:max_bytes].decode("utf-8", errors="ignore")


def is_raw(key: str, value: str) -> bool:
    """True when the value goes to the compiler as is (number, enum, bool or byte array) and not as a string."""
    if STRING_KEY.fullmatch(key):
        return False
    if value.startswith("{"):
        if not BYTE_ARRAY.fullmatch(value):
            raise ValueError(f"{key}: only byte arrays may start with a brace")
        return True
    return bool(RAW_VALUE.fullmatch(value))


def c_string(text: str) -> str:
    """C string literal. Anything but plain ASCII is octal, which always ends after three digits."""
    out = []
    for byte in text.encode("utf-8"):
        char = chr(byte)
        if 0x20 <= byte < 0x7F and char not in '"\\?':
            out.append(char)
        else:
            out.append(f"\\{byte:03o}")
    return '"' + "".join(out) + '"'


def render_header(prefs: dict) -> str:
    """The header that defines every pref. Raises ValueError on a key or value that is not safe to emit."""
    lines = ["// Generated from userPrefs.jsonc. Do not edit.", "#pragma once"]
    for key, value in prefs.items():
        if not MACRO_NAME.fullmatch(key):
            raise ValueError(f"{key!r} is not a macro name")
        text = " ".join(value.split()) if is_raw(key, value) else c_string(value)
        # A variant may define the same macro with -D: the userPrefs win.
        lines += [f"#undef {key}", f"#define {key} {text}"]
    return "\n".join(lines) + "\n"


def header_name(header: str) -> str:
    """SCons does not track a file given with -include, so the name carries the content's hash to force a rebuild."""
    return f"userprefs_{hashlib.sha256(header.encode()).hexdigest()[:12]}.h"
