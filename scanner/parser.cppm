module;
#include <tinyxml2.h>
export module kscanner:parser;
import std;

using std::uint16_t;
using std::uint32_t;

export namespace kscanner {

enum class ArgType { int32, uint32, fixed, string, object, new_id, array, fd };

struct Arg {
    std::string name;
    ArgType     type;
    std::string interface; // for object/new_id types
    std::string enum_ref;  // enum attribute (e.g. "format" or "output.transform")
    bool        nullable = false;
    std::string documentation;
};

struct Enumerant {
    std::string name;
    uint32_t    value = 0;
    std::string documentation;
};

struct Enum {
    std::string            name;
    std::vector<Enumerant> entries;
    bool                   bitfield = false;
    std::string            documentation;
};

struct Message {
    std::string      name;
    std::vector<Arg> args;
    uint16_t         opcode = 0;
    uint32_t         since = 1;
    bool             is_destructor = false;
    std::string      documentation;
};

struct Interface {
    std::string          name;
    uint32_t             version = 1;
    std::vector<Message> requests;
    std::vector<Message> events;
    std::vector<Enum>    enums;
    std::string          documentation;
};

struct Protocol {
    std::string            name;
    std::vector<Interface> interfaces;
    std::string            documentation;
    std::string            copyright;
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

// Enum constants use C integer notation and may name a signed 32-bit wire value.
static uint32_t numeric_attribute(const tinyxml2::XMLElement* el, const char* xml_path, const char* attribute) {
    const std::string_view name = attribute;
    const char* raw = el->Attribute(attribute);
    if (!raw) {
        if (name == "since") return 1;
        std::println(std::cerr, "{}:{}: <{}> requires attribute '{}'", xml_path, el->GetLineNum(), el->Name(), name);
        std::exit(1);
    }

    const bool is_enum = name == "value";
    char* end;
    const auto value = std::strtoll(raw, &end, is_enum ? 0 : 10);
    const auto minimum = is_enum ? std::numeric_limits<std::int32_t>::min() : 1;
    if (end == raw || *end != '\0' || value < minimum || value > std::numeric_limits<uint32_t>::max()) {
        std::println(std::cerr, "{}:{}: invalid {}='{}' on <{}>", xml_path, el->GetLineNum(), name, raw, el->Name());
        std::exit(1);
    }
    return static_cast<uint32_t>(value);
}

static ArgType parse_arg_type(const tinyxml2::XMLElement* el, const char* xml_path) {
    const char* raw = el->Attribute("type");
    if (!raw) {
        std::println(std::cerr, "{}:{}: <arg> requires attribute 'type'", xml_path, el->GetLineNum());
        std::exit(1);
    }
    const std::string_view t = raw;
    if (t == "int") return ArgType::int32;
    if (t == "uint") return ArgType::uint32;
    if (t == "fixed") return ArgType::fixed;
    if (t == "string") return ArgType::string;
    if (t == "object") return ArgType::object;
    if (t == "new_id") return ArgType::new_id;
    if (t == "array") return ArgType::array;
    if (t == "fd") return ArgType::fd;
    std::println(std::cerr, "{}:{}: invalid argument type '{}'", xml_path, el->GetLineNum(), t);
    std::exit(1);
}

// XML indentation surrounds the prose. Relative indentation inside examples is significant.
static std::string element_text(const tinyxml2::XMLElement* el) {
    std::string text;
    if (!el) return text;
    for (auto* child = el->FirstChild(); child; child = child->NextSibling())
        if (const auto* part = child->ToText()) text += part->Value();

    std::vector<std::string_view> lines;
    auto                          margin = std::string_view::npos;
    for (auto line : std::string_view{text} | std::views::split('\n')) {
        auto trimmed = std::string_view{line};
        trimmed = trimmed.substr(0, trimmed.find_last_not_of(" \t\r") + 1);
        if (!trimmed.empty()) margin = std::min(margin, trimmed.find_first_not_of(" \t"));
        if (!lines.empty() || !trimmed.empty()) lines.push_back(trimmed);
    }
    while (!lines.empty() && lines.back().empty())
        lines.pop_back();
    std::string result;
    for (auto line : lines) {
        if (!result.empty()) result += '\n';
        if (!line.empty()) result += line.substr(margin);
    }
    return result;
}

static std::string documentation(const tinyxml2::XMLElement* el) {
    std::string result;
    if (const char* summary = el->Attribute("summary")) result = summary;
    if (const auto* desc = el->FirstChildElement("description")) {
        if (const char* summary = desc->Attribute("summary"); summary && result != summary) {
            if (!result.empty()) result += "\n\n";
            result += summary;
        }
        auto body = element_text(desc);
        if (!body.empty()) {
            if (!result.empty()) result += "\n\n";
            result += body;
        }
    }
    return result;
}

static Arg parse_arg(const tinyxml2::XMLElement* el, const char* xml_path) {
    auto get = [&](const char* attr) -> std::string {
        const char* v = el->Attribute(attr);
        return v ? v : "";
    };
    Arg arg{.name = get("name"), .type = parse_arg_type(el, xml_path)};
    arg.documentation = documentation(el);
    require_identifier(xml_path, arg.name, false, "argument");
    arg.interface = get("interface");
    if (!arg.interface.empty()) require_identifier(xml_path, arg.interface, false, "argument interface");
    arg.enum_ref = get("enum");
    const char* nullable = el->Attribute("allow-null");
    arg.nullable = nullable && std::string_view(nullable) == "true";
    return arg;
}

static Message parse_message(const tinyxml2::XMLElement* el, uint16_t opcode, const char* xml_path) {
    Message m;
    m.name = el->Attribute("name") ? el->Attribute("name") : "";
    m.documentation = documentation(el);
    require_identifier(xml_path, m.name, false, "request/event");
    m.opcode = opcode;
    const char* type = el->Attribute("type");
    m.is_destructor = type && std::string_view(type) == "destructor";
    m.since = numeric_attribute(el, xml_path, "since");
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
    proto.documentation = documentation(root);
    proto.copyright = element_text(root->FirstChildElement("copyright"));
    require_identifier(xml_path, proto.name, false, "protocol");

    for (auto* iface_el = root->FirstChildElement("interface"); iface_el; iface_el = iface_el->NextSiblingElement("interface")) {

        Interface iface;
        iface.name = iface_el->Attribute("name") ? iface_el->Attribute("name") : "";
        iface.documentation = documentation(iface_el);
        require_identifier(xml_path, iface.name, false, "interface");
        iface.version = numeric_attribute(iface_el, xml_path, "version");

        uint16_t req_op = 0;
        for (auto* el = iface_el->FirstChildElement("request"); el; el = el->NextSiblingElement("request"))
            iface.requests.push_back(parse_message(el, req_op++, xml_path));

        uint16_t ev_op = 0;
        for (auto* el = iface_el->FirstChildElement("event"); el; el = el->NextSiblingElement("event"))
            iface.events.push_back(parse_message(el, ev_op++, xml_path));

        for (auto* en_el = iface_el->FirstChildElement("enum"); en_el; en_el = en_el->NextSiblingElement("enum")) {
            Enum en;
            en.name = en_el->Attribute("name") ? en_el->Attribute("name") : "";
            en.documentation = documentation(en_el);
            // Enum and entry names allow a leading digit (e.g. wl_output.transform's
            // "90") because codegen always prefixes them before emitting.
            require_identifier(xml_path, en.name, true, "enum");
            const char* bf = en_el->Attribute("bitfield");
            en.bitfield = bf && std::string_view(bf) == "true";
            for (auto* entry = en_el->FirstChildElement("entry"); entry; entry = entry->NextSiblingElement("entry")) {
                Enumerant e;
                e.name = entry->Attribute("name") ? entry->Attribute("name") : "";
                e.documentation = documentation(entry);
                require_identifier(xml_path, e.name, true, "enum entry");
                e.value = numeric_attribute(entry, xml_path, "value");
                en.entries.push_back(std::move(e));
            }
            iface.enums.push_back(std::move(en));
        }

        proto.interfaces.push_back(std::move(iface));
    }

    return proto;
}

} // namespace kscanner
