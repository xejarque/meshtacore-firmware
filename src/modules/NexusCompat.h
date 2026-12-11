// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

// Jentastic's command names under the /nexus, /jt, /jent and /jentastic roots, so the Nexus Android app
// (derpyspike/nexus-android) can talk to this firmware. Only names of the app's catalog that this firmware spells
// differently are listed (test/test_nexus_compat checks the whole catalog): this firmware dropped the SET prefix from
// its setters. The arguments and the replies stay as they are.

#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

struct JentasticName {
    const char *jentastic;
    const char *ours;
};

inline const JentasticName *jentasticNames(size_t *count)
{
    static const JentasticName NAMES[] = {
        {"SETCHNAME", "CHNAME"}, {"SETCHPSK", "CHPSK"}, {"SETHEX", "HEX"},  {"SETHEXOUT", "HEXOUT"},
        {"SETPOWER", "TXPOWER"}, {"SETROLE", "ROLE"},   {"SETTINGS", "ST"},  
    };
    *count = sizeof(NAMES) / sizeof(NAMES[0]);
    return NAMES;
}

/// The entry whose Jentastic name is the first word of `body`, or nullptr when it has none.
inline const JentasticName *findJentasticName(const char *body)
{
    size_t count = 0;
    const JentasticName *names = jentasticNames(&count);
    for (size_t i = 0; i < count; i++) {
        const size_t n = strlen(names[i].jentastic);
        if (strncasecmp(body, names[i].jentastic, n) == 0 && (body[n] == '\0' || isspace((unsigned char)body[n])))
            return &names[i];
    }
    return nullptr;
}

/// `body` with its first word in this firmware's name, written to `buf` when it changes. nullptr when the result does
/// not fit `buf`: running a cut command would do something else than what was sent.
inline const char *toOurCommandName(const char *body, char *buf, size_t bufLen)
{
    const JentasticName *name = findJentasticName(body);
    if (!name)
        return body;
    const int written = snprintf(buf, bufLen, "%s%s", name->ours, body + strlen(name->jentastic));
    return (written >= 0 && (size_t)written < bufLen) ? buf : nullptr;
}
