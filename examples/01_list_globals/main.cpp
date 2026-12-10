import kamiwayland;
import wl;
import std;

int main() {
    auto result = kamiwayland::Display::connect();
    if (!result) {
        std::print(std::cerr, "error: {}\n", result.error());
        return 1;
    }
    auto& display = *result;

    auto registry = wl::get_registry(display);
    // Wait for the initial registry announcements before listing globals.
    if (auto r = display.roundtrip(); !r) {
        std::print(std::cerr, "error: {}\n", r.error());
        return 1;
    }
    for (const auto& global : registry->globals())
        std::println("{:4}  {}  v{}", global.name, global.interface, global.version);
}
