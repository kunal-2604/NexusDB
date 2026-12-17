#include "nexus/error.hpp"

#include <sstream>

namespace nexus {

std::string Error::format() const {
    std::ostringstream out;
    out << '[' << to_string(code) << "] " << message;
    if (!detail.empty()) {
        out << " (" << detail << ')';
    }
    return out.str();
}

}  // namespace nexus
