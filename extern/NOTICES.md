# Notices: code and data from others

vecwell has the license [Apache-2.0](../LICENSE). It also contains the parts below, and their licenses ask for these notices.
If you give somebody a built vecwell, give them this file and the named license files too.

| Part | License | Copyright | In `vecwell` (program) | In `libvecwell` (library, Python) |
|---|---|---|---|---|
| [cpp-httplib](https://github.com/yhirose/cpp-httplib) 0.72.0 | [MIT](httplib/LICENSE) | 2017 yhirose (Yuji Hirose) | yes | no |
| [nlohmann/json](https://github.com/nlohmann/json) 3.12.0 | [MIT](json/LICENSE) | 2013-2025 Niels Lohmann | yes | yes |
| Unicode data 15.0.0, as tables in `src/text/unicode_table.h` | [Unicode-3.0](unicode/LICENSE) | 1991-2026 Unicode, Inc. | yes | yes |
| [doctest](https://github.com/doctest/doctest) 2.5.3 | [MIT](doctest/LICENSE) | 2016-2023 Viktor Kirilov | no, only in the tests | no |

`json/json.hpp` itself contains code from other people. Its comments name them:

| Part of `json.hpp` | License | Copyright |
|---|---|---|
| Printing of floating point numbers (Grisu2) | MIT | 2009 Florian Loitsch |
| The UTF-8 decoder | MIT | 2008-2009 Bjoern Hoehrmann |
| Hedley, macros for compilers | the file header says MIT | 2016-2021 Evan Nemerson |
| Integer sequences from Abseil | Apache-2.0 | 2018 The Abseil Authors |

The Abseil part is only for compilers without C++14. vecwell uses C++20, so the compiler skips it.

[README.md](README.md) has the versions, the release dates and the SHA-256 of each file.
