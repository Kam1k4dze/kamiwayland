export module kscanner:codegen;
import :parser;
import std;

export namespace kscanner {
struct ProtocolModule {
    std::string name;
    Protocol    protocol;
};

void generate(std::span<const ProtocolModule> modules, const std::filesystem::path& outdir);
} // namespace kscanner
