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

// Nexus also accepts scientific notation. Leave sensor parsing and its end-pointer contract unchanged.
inline double parseScientificDecimal(const char *text, const char **end = nullptr, bool *underflow = nullptr)
{
    const char *p;
    double value = parseDecimal(text, &p);
    const bool nonzero = value != 0;
    if (p != text && (*p == 'e' || *p == 'E')) {
        const char *q = p + 1;
        const bool negative = *q == '-';
        if (*q == '+' || *q == '-')
            ++q;
        if (*q >= '0' && *q <= '9') {
            unsigned exponent = 0;
            do {
                if (exponent < 1024)
                    exponent = exponent * 10 + (*q - '0');
                ++q;
            } while (*q >= '0' && *q <= '9');
            p = q;
            if (value != 0) {
                // No finite nonzero double can remain finite and nonzero after scaling by more than 10^632.
                if (exponent > 1024)
                    exponent = 1024;
                while (exponent >= 256) {
                    value = negative ? value / 1e256 : value * 1e256;
                    exponent -= 256;
                }
                for (double power = 10; exponent;) {
                    if (exponent & 1)
                        value = negative ? value / power : value * power;
                    exponent >>= 1;
                    if (exponent)
                        power *= power;
                }
            }
        }
    }
    if (end)
        *end = p;
    if (underflow)
        *underflow = nonzero && value == 0;
    return value;
}
