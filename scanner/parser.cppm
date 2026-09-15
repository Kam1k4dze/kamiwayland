module;
#include <tinyxml2.h>
export module kscanner:parser;
import std;

using std::uint16_t;
using std::uint32_t;

export namespace kscanner {

enum class ArgType { int32, uint32, fixed, string, object, new_id, array, fd, unknown };

struct Arg {
    std::string name;
    ArgType     type = ArgType::unknown;
    std::string interface; // for object/new_id types
    std::string enum_ref;  // enum attribute (e.g. "format" or "output.transform")
    bool        nullable = false;
    uint32_t    since = 1;
};

struct Enumerant {
    std::string name;
    uint32_t    value = 0;
};

struct Enum {
    std::string            name;
    std::vector<Enumerant> entries;
    bool                   bitfield = false;
};

struct Message {
    std::string      name;
    std::vector<Arg> args;
    uint16_t         opcode = 0;
    uint32_t         since = 1;
    bool             is_destructor = false;
};

struct Interface {
    std::string          name;
    uint32_t             version = 1;
    std::vector<Message> requests;
    std::vector<Message> events;
    std::vector<Enum>    enums;
};

struct Protocol {
    std::string            name;
    std::vector<Interface> interfaces;
};

[[nodiscard]] Protocol parse(const char* xml_path);

} // namespace kscanner

namespace kscanner {

// Matches wayland-scanner's own validate_identifier: codegen trusts XML names to
// already be valid C++ identifiers and doesn't re-check them, so a bad one would
// otherwise surface as a confusing compile error far from the actual XML line.
// allow_leading_digit is for names codegen always prefixes before emitting (enum
// and entry names, e.g. wl_output.transform's "90" - wayland-scanner's
// TRAILING_IDENT); everything else forbids a leading digit (STANDALONE_IDENT).
[[nodiscard]] static bool is_valid_identifier(std::string_view name, bool allow_leading_digit) {
    if (name.empty()) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        char c = name[i];
        bool is_alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        bool is_digit = c >= '0' && c <= '9';
        bool leading = i == 0 && !allow_leading_digit;
        if (!is_alpha && c != '_' && (leading || !is_digit)) return false;
    }
    return true;
}

static void require_identifier(const char* xml_path, std::string_view name, bool allow_leading_digit, std::string_view what) {
    if (!is_valid_identifier(name, allow_leading_digit)) {
        std::println(std::cerr, "{}: \"{}\" is not a valid {} name", xml_path, name, what);
        std::exit(1);
    }
}

static ArgType normalize_type(std::string_view t) {
    if (t == "int") return ArgType::int32;
    if (t == "uint") return ArgType::uint32;
    if (t == "fixed") return ArgType::fixed;
    if (t == "string") return ArgType::string;
    if (t == "object") return ArgType::object;
    if (t == "new_id") return ArgType::new_id;
    if (t == "array") return ArgType::array;
    if (t == "fd") return ArgType::fd;
    return ArgType::unknown;
}

static Arg parse_arg(const tinyxml2::XMLElement* el, const char* xml_path) {
    Arg  arg;
    auto get = [&](const char* attr) -> std::string {
        const char* v = el->Attribute(attr);
        return v ? v : "";
    };
    arg.name = get("name");
    require_identifier(xml_path, arg.name, false, "argument");
    arg.type = normalize_type(get("type"));
    arg.interface = get("interface");
    if (!arg.interface.empty()) require_identifier(xml_path, arg.interface, false, "argument interface");
    arg.enum_ref = get("enum");
    const char* nullable = el->Attribute("allow-null");
    arg.nullable = nullable && std::string_view(nullable) == "true";
    if (const char* s = el->Attribute("since")) arg.since = std::stoul(s);
    return arg;
}

static Message parse_message(const tinyxml2::XMLElement* el, uint16_t opcode, const char* xml_path) {
    Message m;
    m.name = el->Attribute("name") ? el->Attribute("name") : "";
    require_identifier(xml_path, m.name, false, "request/event");
    m.opcode = opcode;
    const char* type = el->Attribute("type");
    m.is_destructor = type && std::string_view(type) == "destructor";
    if (const char* s = el->Attribute("since")) m.since = std::stoul(s);
    for (auto* a = el->FirstChildElement("arg"); a; a = a->NextSiblingElement("arg"))
        m.args.push_back(parse_arg(a, xml_path));
    return m;
}

Protocol parse(const char* xml_path) {
    tinyxml2::XMLDocument doc;
    if (doc.LoadFile(xml_path) != tinyxml2::XML_SUCCESS) {
        std::println(std::cerr, "parse: {}: {}", xml_path, doc.ErrorStr());
        std::exit(1);
    }

    auto* root = doc.FirstChildElement("protocol");
    if (!root) {
        std::println(std::cerr, "{}: no <protocol> root element", xml_path);
        std::exit(1);
    }

    Protocol proto;
    proto.name = root->Attribute("name") ? root->Attribute("name") : "";
    require_identifier(xml_path, proto.name, false, "protocol");

    for (auto* iface_el = root->FirstChildElement("interface"); iface_el; iface_el = iface_el->NextSiblingElement("interface")) {

        Interface iface;
        iface.name = iface_el->Attribute("name") ? iface_el->Attribute("name") : "";
        require_identifier(xml_path, iface.name, false, "interface");
        iface.version = iface_el->UnsignedAttribute("version");
        // Mandatory, matching wayland-scanner - a silent 0 would bake
        // interface_version = 0 into the generated class and turn a missing
        // attribute into a runtime abort on the first version-gated request.
        if (iface.version == 0) {
            std::println(std::cerr, "{}: interface \"{}\" has no version attribute", xml_path, iface.name);
            std::exit(1);
        }

        uint16_t req_op = 0;
        for (auto* el = iface_el->FirstChildElement("request"); el; el = el->NextSiblingElement("request"))
            iface.requests.push_back(parse_message(el, req_op++, xml_path));

        uint16_t ev_op = 0;
        for (auto* el = iface_el->FirstChildElement("event"); el; el = el->NextSiblingElement("event"))
            iface.events.push_back(parse_message(el, ev_op++, xml_path));

        for (auto* en_el = iface_el->FirstChildElement("enum"); en_el; en_el = en_el->NextSiblingElement("enum")) {
            Enum en;
            en.name = en_el->Attribute("name") ? en_el->Attribute("name") : "";
            // Enum and entry names allow a leading digit (e.g. wl_output.transform's
            // "90") because codegen always prefixes them before emitting.
            require_identifier(xml_path, en.name, true, "enum");
            const char* bf = en_el->Attribute("bitfield");
            en.bitfield = bf && std::string_view(bf) == "true";
            for (auto* entry = en_el->FirstChildElement("entry"); entry; entry = entry->NextSiblingElement("entry")) {
                Enumerant e;
                e.name = entry->Attribute("name") ? entry->Attribute("name") : "";
                require_identifier(xml_path, e.name, true, "enum entry");
                const char* val = entry->Attribute("value");
                e.value = val ? static_cast<uint32_t>(std::stoul(val, nullptr, 0)) : 0u;
                en.entries.push_back(std::move(e));
            }
            iface.enums.push_back(std::move(en));
        }

        proto.interfaces.push_back(std::move(iface));
    }

    return proto;
}

} // namespace kscanner
