// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#pragma once

// strtod() for plain decimals ([+-]digits[.digits], same result up to 15 digits and same `end` contract); no exponent, inf
// or nan, which keeps newlib's strtod and its locale tables (about 5.5 KB) out of the image.
inline double parseDecimal(const char *text, const char **end = nullptr)
{
    const auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
    const char *p = text;
    while (*p == ' ' || (*p >= '\t' && *p <= '\r'))
        p++;
    const bool negative = *p == '-';
    if (*p == '+' || *p == '-')
        p++;

    double digits = 0;
    double scale = 1;
    bool anyDigit = false;
    for (; isDigit(*p); p++, anyDigit = true)
        digits = digits * 10 + (*p - '0');
    if (*p == '.') {
        const char *fraction = p + 1;
        for (; isDigit(*fraction); fraction++, anyDigit = true) {
            digits = digits * 10 + (*fraction - '0');
            scale *= 10;
        }
        if (anyDigit)
            p = fraction;
    }

    if (end)
        *end = anyDigit ? p : text;
    if (!anyDigit)
        return 0;
    const double value = digits / scale;
    return negative ? -value : value;
}
