#include "lantern/app.hpp"
#include <iostream>
namespace lantern {
int native_app() {
    std::cerr << "Native UI is supported on Windows and macOS. Use --help for diagnostics.\n";
    return 1;
}
void native_inject(const InputDelta&) {
}
} // namespace lantern
