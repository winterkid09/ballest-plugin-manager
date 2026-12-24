#include "capture_check.hpp"

#include <cstdio>

namespace recording {

void Check(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        char code[24];
        std::snprintf(code, sizeof code, " (0x%08lx)", static_cast<unsigned long>(result));
        throw Failure{std::string(operation) + code};
    }
}
void Require(bool ok, const char* operation) { if (!ok) throw Failure{operation}; }

}
