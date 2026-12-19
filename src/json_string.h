// SPDX-License-Identifier: MPL-2.0
#ifndef OMKTR_JSON_STRING_H_
#define OMKTR_JSON_STRING_H_

#include <string>
#include <string_view>

#include "stringprintf.h"

inline std::string JsonString(std::string_view value) {
  std::string result = "\"";
  for (unsigned char c : value) {
    if (c == '"' || c == '\\') {
      result += '\\';
      result += c;
    } else if (c < 32) {
      result += StringPrintf("\\u%04x", c);
    } else {
      result += c;
    }
  }
  return result + '"';
}

#endif  // OMKTR_JSON_STRING_H_
