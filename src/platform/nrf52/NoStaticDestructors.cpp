// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.

// The firmware never returns from main() nor calls exit(), so static destructors never run. Not registering them lets LTO
// drop every one of them and newlib's exit table (1.4 KB of flash and 264 B of RAM on the ThinkNode M1).
extern "C" int __aeabi_atexit(void *, void (*)(void *), void *)
{
    return 0;
}

extern "C" int __cxa_atexit(void (*)(void *), void *, void *)
{
    return 0;
}
