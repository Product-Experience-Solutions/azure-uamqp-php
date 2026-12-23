#pragma once

#include <string>

// Return the byte length of a Unicode scalar at offset, or zero for malformed UTF-8.
inline size_t utf8_sequence_length(const std::string &text, size_t offset)
{
    const unsigned char first = text[offset];
    if (first < 0x80) {
        return 1;
    }

    size_t length = 0;
    if (first >= 0xc2 && first <= 0xdf) {
        length = 2;
    } else if (first >= 0xe0 && first <= 0xef) {
        length = 3;
    } else if (first >= 0xf0 && first <= 0xf4) {
        length = 4;
    }
    if (length == 0 || text.size() - offset < length) {
        return 0;
    }

    const unsigned char second = text[offset + 1];
    if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
        (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90)) {
        return 0;
    }
    for (size_t index = 1; index < length; ++index) {
        const unsigned char continuation = text[offset + index];
        if (continuation < 0x80 || continuation > 0xbf) {
            return 0;
        }
    }
    return length;
}
