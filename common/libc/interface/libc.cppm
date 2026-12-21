module;

#include <cctype>
#include <cinttypes>
#include <cstdlib>
#include <cstring>

export module erebus.libc;

export namespace std {
using std::abs;
using std::atoi;
using std::atol;
using std::atoll;
using std::bsearch;
using std::div;
using std::div_t;
using std::isalnum;
using std::isalpha;
using std::isblank;
using std::iscntrl;
using std::isdigit;
using std::isgraph;
using std::islower;
using std::isprint;
using std::ispunct;
using std::isspace;
using std::isupper;
using std::isxdigit;
using std::labs;
using std::ldiv;
using std::ldiv_t;
using std::llabs;
using std::lldiv;
using std::lldiv_t;
using std::memchr;
using std::memcmp;
using std::memcpy;
using std::memmove;
using std::memset;
using std::qsort;
using std::strcat;
using std::strchr;
using std::strcmp;
using std::strcpy;
using std::strcspn;
using std::strlen;
using std::strncat;
using std::strncmp;
using std::strncpy;
using std::strpbrk;
using std::strrchr;
using std::strspn;
using std::strstr;
using std::strtok;
using std::strtol;
using std::strtoll;
using std::strtoul;
using std::strtoull;
using std::tolower;
using std::toupper;
}  // namespace std
