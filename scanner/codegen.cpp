module kscanner;
import :parser;
import std;

using std::size_t;
using std::uint32_t;
using std::uint8_t;
using enum kscanner::ArgType;

static std::string to_pascal(std::string_view s) {
    std::string out;
    bool        cap = true;
    for (char c : s) {
        if (c == '_')
            cap = true;
        else if (cap) {
            out += static_cast<char>(std::toupper(c));
            cap = false;
        } else
            out += c;
    }
    return out;
}

static std::string find_prefix(const kscanner::Protocol& proto) {
    if (proto.interfaces.empty()) return {};
    size_t len = proto.interfaces[0].name.size();
    for (const auto& iface : proto.interfaces) {
        size_t n = std::min(len, iface.name.size());
        size_t i = 0;
        while (i < n && iface.name[i] == proto.interfaces[0].name[i])
            ++i;
        len = i;
    }
    auto pfx = proto.interfaces[0].name.substr(0, len);
    auto pos = pfx.rfind('_');
    return pos != std::string::npos ? pfx.substr(0, pos + 1) : "";
}

static std::string class_name(const std::string& iface_name, const std::string& pfx) {
    std::string_view s = iface_name;
    if (s.starts_with(pfx)) s.remove_prefix(pfx.size());
    return to_pascal(s);
}

static std::string sanitize(std::string_view name) {
    std::string s(name);
    // Enum entry names can start with digits (e.g. wl_output::transform "90").
    if (!s.empty() && std::isdigit(static_cast<unsigned char>(s[0]))) s = 'v' + s;
    // clang-format off
    constexpr std::array keywords{"alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break", "case", "catch",
    "char", "char8_t", "char16_t", "char32_t", "class", "compl", "concept", "const", "consteval", "constexpr", "constinit",
    "const_cast", "continue", "contract_assert", "co_await", "co_return", "co_yield", "decltype", "default", "delete", "do", "double",
    "dynamic_cast", "else", "enum", "explicit", "export", "extern", "false", "float", "for", "friend", "goto", "if", "inline", "int",
    "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq", "nullptr", "operator", "or", "or_eq", "private", "protected",
    "public", "register", "reinterpret_cast", "requires", "return", "short", "signed", "sizeof", "static", "static_assert",
    "static_cast", "struct", "switch", "this", "thread_local", "throw", "true", "try", "typedef", "typeid", "typename", "union",
    "unsigned", "using", "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq"};
    // clang-format on
    if (std::ranges::contains(keywords, s)) s += '_';
    return s;
}

struct InterfaceType {
    std::string                module;
    std::string                name;
    const kscanner::Interface& definition;
};
using InterfaceTypes = std::map<std::string, InterfaceType, std::less<>>;

struct ModuleTypes {
    const InterfaceTypes& interfaces;
    const std::string&    module;
    std::set<std::string> imports;

    const InterfaceType& lookup(std::string_view name, const kscanner::Interface& receiver) const {
        auto it = interfaces.find(name);
        if (it == interfaces.end()) {
            std::println(std::cerr, "generate: {} references unknown interface '{}'; include its protocol XML", receiver.name, name);
            std::exit(1);
        }
        return it->second;
    }

    std::string cpp_name(const InterfaceType& type) {
        if (type.module == module) return type.name;
        imports.insert(type.module);
        return "::" + type.module + "::" + type.name;
    }

    std::string object_type(const kscanner::Arg& arg, const kscanner::Interface& receiver) {
        return arg.interface.empty() ? "kamiwayland::Object" : cpp_name(lookup(arg.interface, receiver));
    }

    std::string enum_type(std::string_view ref, const kscanner::Interface& receiver) {
        const InterfaceType* owner = &lookup(receiver.name, receiver);
        if (const auto dot = ref.find('.'); dot != ref.npos) {
            const auto name = ref.substr(0, dot);
            ref.remove_prefix(dot + 1);
            if (const auto it = interfaces.find(name); it != interfaces.end()) {
                owner = &it->second;
            } else {
                // Older inputs also use a local interface name with its protocol prefix removed.
                const auto shorthand = to_pascal(name);
                const auto local = std::ranges::find_if(interfaces, [&](const auto& entry) {
                    const auto& type = entry.second;
                    return type.module == owner->module && std::ranges::equal(type.name, shorthand, [](char a, char b) {
                               return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
                           });
                });
                if (local == interfaces.end()) {
                    std::println(std::cerr, "generate: {} references unknown enum '{}.{}'; include its protocol XML", receiver.name, name,
                                 ref);
                    std::exit(1);
                }
                owner = &local->second;
            }
        }
        if (std::ranges::find(owner->definition.enums, ref, &kscanner::Enum::name) == owner->definition.enums.end()) {
            std::println(std::cerr, "generate: {} has no enum named '{}'", owner->definition.name, ref);
            std::exit(1);
        }
        return cpp_name(*owner) + to_pascal(ref);
    }
};

static std::string ev_cb_type(const kscanner::Arg& arg, const kscanner::Interface& iface, ModuleTypes& types) {
    if (arg.type == int32) {
        if (!arg.enum_ref.empty()) return types.enum_type(arg.enum_ref, iface);
        return "int32_t";
    }
    if (arg.type == uint32) {
        if (!arg.enum_ref.empty()) return types.enum_type(arg.enum_ref, iface);
        return "uint32_t";
    }
    if (arg.type == fixed) return "kamiwayland::Fixed";
    if (arg.type == string) return arg.nullable ? "std::optional<std::string_view>" : "std::string_view";
    if (arg.type == object && !arg.interface.empty()) return types.object_type(arg, iface) + "*";
    if (arg.type == fd) return "kamiwayland::OwnedFd";
    if (arg.type == array) return "kamiwayland::Array";
    if (arg.type == new_id && !arg.interface.empty()) return std::format("std::unique_ptr<{}>", types.object_type(arg, iface));
    return "uint32_t";
}

static std::pair<std::string, std::string> req_arg_cxx(const kscanner::Arg& arg, const kscanner::Interface& iface, ModuleTypes& types) {
    std::string nm = sanitize(arg.name);
    if (arg.type == int32) {
        if (!arg.enum_ref.empty()) return {types.enum_type(arg.enum_ref, iface), nm};
        return {"int32_t", nm};
    }
    if (arg.type == uint32) {
        if (!arg.enum_ref.empty()) return {types.enum_type(arg.enum_ref, iface), nm};
        return {"uint32_t", nm};
    }
    if (arg.type == fixed) return {"kamiwayland::Fixed", nm};
    if (arg.type == string) return {arg.nullable ? "std::optional<std::string_view>" : "std::string_view", nm};
    if (arg.type == fd) return {"int", std::format("kamiwayland::Fd{{{}}}", nm)};
    if (arg.type == array) return {"kamiwayland::Array", nm};
    if (arg.type == object) {
        std::string cn = types.object_type(arg, iface);
        return {arg.nullable ? cn + "*" : cn + "&", nm};
    }
    return {"uint32_t", nm};
}

static std::vector<size_t> topo_sort(const kscanner::Protocol& proto) {
    size_t                        n = proto.interfaces.size();
    std::map<std::string, size_t> idx;
    for (size_t i = 0; i < n; ++i)
        idx[proto.interfaces[i].name] = i;

    std::vector<std::vector<size_t>> deps(n);
    for (size_t i = 0; i < n; ++i) {
        const auto& iface = proto.interfaces[i];
        auto        add = [&](const std::string& name) {
            auto it = idx.find(name);
            if (it != idx.end() && it->second != i) deps[i].push_back(it->second);
        };
        for (const auto& req : iface.requests)
            for (const auto& arg : req.args)
                if (arg.type == new_id && !arg.interface.empty()) add(arg.interface);
        for (const auto& ev : iface.events)
            for (const auto& arg : ev.args)
                if (arg.type == new_id && !arg.interface.empty()) add(arg.interface);
    }

    // Kahn's algorithm
    std::vector<size_t>              in_degree(n, 0);
    std::vector<std::vector<size_t>> rev(n);
    for (size_t i = 0; i < n; ++i)
        for (size_t d : deps[i]) {
            rev[d].push_back(i);
            ++in_degree[i];
        }

    std::queue<size_t> q;
    for (size_t i = 0; i < n; ++i)
        if (in_degree[i] == 0) q.push(i);

    std::vector<size_t> order;
    order.reserve(n);
    while (!q.empty()) {
        size_t cur = q.front();
        q.pop();
        order.push_back(cur);
        for (size_t nxt : rev[cur])
            if (--in_degree[nxt] == 0) q.push(nxt);
    }
    if (order.size() != n) {
        std::set<size_t> done(order.begin(), order.end());
        for (size_t i = 0; i < n; ++i)
            if (!done.contains(i)) order.push_back(i);
    }
    return order;
}

static std::string comment(std::string_view prose, std::string_view prefix) {
    std::string out;
    while (!prose.empty()) {
        const auto end = prose.find_first_of("\r\n");
        const auto line = prose.substr(0, end);
        prose.remove_prefix(line.size());
        if (prose.starts_with("\r")) prose.remove_prefix(1);
        if (prose.starts_with("\n")) prose.remove_prefix(1);
        out += prefix;
        if (!line.empty()) {
            out += ' ';
            out += line;
            // A backslash before a newline splices the next source line into this comment.
            const auto last = line.find_last_not_of(" \t\r\v\f");
            if (last != line.npos && line[last] == '\\') out += " <!-- -->";
        }
        out += '\n';
    }
    return out;
}

static std::string message_comment(const kscanner::Message& msg, std::string_view prefix) {
    auto prose = msg.documentation;
    bool first = true;
    for (const auto& arg : msg.args) {
        if (arg.documentation.empty()) continue;
        if (first) {
            if (!prose.empty()) prose += "\n\n";
            prose += "Protocol arguments\n";
            first = false;
        }
        prose += std::format("\n- `{}` — {}", arg.name, arg.documentation);
    }
    return comment(prose, prefix);
}

static std::string emit_enum(const kscanner::Enum& en, const kscanner::Interface& iface, const std::string& pfx) {
    std::string full = class_name(iface.name, pfx) + to_pascal(en.name);
    auto        out = comment(en.documentation, "///");
    out += std::format("enum class {} : uint32_t {{\n", full);
    for (const auto& e : en.entries) {
        out += comment(e.documentation, "    ///");
        out += std::format("    {} = {},\n", sanitize(e.name), e.value);
    }
    out += "};\n";
    if (en.bitfield) {
        out += std::format("constexpr {0} operator|({0} a, {0} b) noexcept {{\n"
                           "    return static_cast<{0}>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));\n"
                           "}}\n"
                           "constexpr {0} operator&({0} a, {0} b) noexcept {{\n"
                           "    return static_cast<{0}>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));\n"
                           "}}\n"
                           "constexpr {0} operator~({0} a) noexcept {{\n"
                           "    return static_cast<{0}>(~static_cast<uint32_t>(a));\n"
                           "}}\n"
                           "constexpr bool has({0} a, {0} b) noexcept {{\n"
                           "    return static_cast<uint32_t>(a & b) != 0;\n"
                           "}}\n",
                           full);
    }
    out += "\n";
    return out;
}

static bool one_shot(const kscanner::Interface& iface) {
    return iface.requests.empty() && iface.events.size() == 1 && iface.events.front().is_destructor;
}

// Shared by the member-function and free-function one-shot factories below.
struct CbSig {
    std::string types, params, fwd;
};
static CbSig event_cb_sig(const kscanner::Message& ev, const kscanner::Interface& target, ModuleTypes& types) {
    CbSig sig;
    for (const auto& a : ev.args) {
        const std::string t = ev_cb_type(a, target, types);
        sig.types += (sig.types.empty() ? "" : ", ") + t;
        sig.params += (sig.params.empty() ? "" : ", ") + t + " " + sanitize(a.name);
        sig.fwd += (sig.fwd.empty() ? "" : ", ") + std::format("std::move({})", sanitize(a.name));
    }
    return sig;
}

static std::string emit_one_shot_factory(const kscanner::Message& req, const kscanner::Interface& iface, const InterfaceType& target,
                                         ModuleTypes& types) {
    const std::string  cls = types.cpp_name(target);
    const auto&        ev = target.definition.events[0];
    const CbSig        sig = event_cb_sig(ev, target.definition, types);
    const std::string &cb_types = sig.types, &cb_params = sig.params, &cb_fwd = sig.fwd;

    std::string params, send_args;
    for (const auto& arg : req.args) {
        if (arg.type == new_id) {
            send_args += (send_args.empty() ? "" : ", ") + std::string("obj->id()");
            continue;
        }
        auto [pt, se] = req_arg_cxx(arg, iface, types);
        params += (params.empty() ? "" : ", ") + pt + " " + sanitize(arg.name);
        send_args += (send_args.empty() ? "" : ", ") + se;
    }
    const std::string handler = std::format("std::function<void({})>", cb_types);
    params += (params.empty() ? "" : ", ") + handler + " on_" + ev.name;

    std::string out = "    /// @note Retiring or destroying this proxy cancels its pending completion handler.\n";
    out += std::format("    void {}({}) {{\n", sanitize(req.name), params);
    if (req.since > 1) out += std::format("        version_check({}, \"{}\");\n", req.since, req.name);
    out += std::format("        auto obj = alloc_object<{}>(m_version);\n", cls);
    out += std::format("        obj->on_{} = [cb = std::move(on_{})]({}&{}{}) {{\n", ev.name, ev.name, cls, cb_params.empty() ? "" : ", ",
                       cb_params);
    out += std::format("            if (cb) cb({});\n        }};\n", cb_fwd);
    out += std::format("        send({}{});\n", req.opcode, send_args.empty() ? "" : ", " + send_args);
    out += "        own_object(std::move(obj));\n    }\n\n";
    return out;
}

static std::string request_send(const kscanner::Message& req, const std::string& args) {
    return std::format("{}({}{})", req.is_destructor ? "send_destructor" : "send", req.opcode, args.empty() ? "" : ", " + args);
}

static std::string emit_factory(const kscanner::Message& req, size_t nid, const kscanner::Interface& iface, ModuleTypes& types) {
    const auto& target = types.lookup(req.args[nid].interface, iface);
    // A consuming factory cannot own the callback it returns.
    if (!req.is_destructor && one_shot(target.definition)) return emit_one_shot_factory(req, iface, target, types);
    const std::string ret = types.cpp_name(target);
    std::string       params, send_args;
    for (const auto& arg : req.args) {
        if (arg.type == new_id) {
            send_args += (send_args.empty() ? "" : ", ") + std::string("obj->id()");
            continue;
        }
        auto [pt, se] = req_arg_cxx(arg, iface, types);
        params += (params.empty() ? "" : ", ") + pt + " " + sanitize(arg.name);
        send_args += (send_args.empty() ? "" : ", ") + se;
    }
    std::string out;
    if (req.is_destructor) out += "    /// @note This request retires the sender. The caller owns the returned proxy.\n";
    out += std::format("    [[nodiscard]] std::unique_ptr<{}> {}({}) {{\n", ret, sanitize(req.name), params);
    if (req.since > 1) out += std::format("        version_check({}, \"{}\");\n", req.since, req.name);
    out += std::format("        auto obj = alloc_object<{}>(m_version);\n", ret);
    out += std::format("        {};\n", request_send(req, send_args));
    out += "        return obj;\n    }\n\n";
    return out;
}

static std::string emit_template_bind(const kscanner::Message& req, const kscanner::Interface& iface, ModuleTypes& types) {
    std::string params, send_args;
    for (const auto& arg : req.args) {
        if (arg.type == new_id) {
            send_args += (send_args.empty() ? "" : ", ") + std::string("T::interface_name, ver, obj->id()");
            continue;
        }
        auto [pt, se] = req_arg_cxx(arg, iface, types);
        params += (params.empty() ? "" : ", ") + pt + " " + sanitize(arg.name);
        send_args += (send_args.empty() ? "" : ", ") + se;
    }
    params += (params.empty() ? "" : ", ") + std::string("uint32_t version");
    std::string out;
    // bind<T>: caps version at the negotiated interface version
    out += "    template<kamiwayland::WaylandInterface T>\n";
    out += std::format("    [[nodiscard]] std::unique_ptr<T> {}({}) {{\n", sanitize(req.name), params);
    if (req.since > 1) out += std::format("        version_check({}, \"{}\");\n", req.since, req.name);
    out += "        const uint32_t ver = std::min(version, T::interface_version);\n";
    out += "        auto obj = alloc_object<T>(ver);\n";
    out += std::format("        {};\n", request_send(req, send_args));
    out += "        return obj;\n    }\n\n";
    const std::string fwd = [&] {
        std::string args;
        for (const auto& arg : req.args) {
            if (arg.type == new_id) continue;
            args += (args.empty() ? "" : ", ") + sanitize(arg.name);
        }
        args += (args.empty() ? "" : ", ") + std::string("version");
        return args;
    }();
    out += "    template<kamiwayland::WaylandInterface T>\n";
    out += std::format("    bool try_{}(std::string_view iface, {}, std::unique_ptr<T>& target,\n"
                       "                  uint32_t min_version = 1) {{\n",
                       req.name, params);
    out += "        if (iface != T::interface_name) return false;\n";
    out += "        const auto supported = std::min(version, T::interface_version);\n";
    out += "        if (supported < min_version) {\n";
    out += "            std::println(std::cerr,\n"
           "                         \"kamiwayland: {} can bind at version {}, but this client needs {}\",\n"
           "                         T::interface_name, supported, min_version);\n";
    out += "            return false;\n";
    out += "        }\n";
    out += std::format("        target = {}<T>({});\n", sanitize(req.name), fwd);
    out += "        return true;\n    }\n\n";
    return out;
}

static std::string emit_regular_request(const kscanner::Message& req, const kscanner::Interface& iface, ModuleTypes& types) {
    std::string params, send_args;
    for (const auto& arg : req.args) {
        auto [pt, se] = req_arg_cxx(arg, iface, types);
        params += (params.empty() ? "" : ", ") + pt + " " + sanitize(arg.name);
        send_args += (send_args.empty() ? "" : ", ") + se;
    }
    const auto call = request_send(req, send_args);
    if (req.since <= 1) return std::format("    void {}({}) {{ {}; }}\n\n", sanitize(req.name), params, call);
    return std::format("    void {}({}) {{\n        version_check({}, \"{}\");\n        {};\n    }}\n\n", sanitize(req.name), params,
                       req.since, req.name, call);
}

static void emit_dispatch_arg(const kscanner::Arg& arg, const kscanner::Interface& iface, std::string& decls, std::string& objects,
                              std::string& call_args, ModuleTypes& types) {
    std::string vn = sanitize(arg.name);

    if (arg.type == fd) {
        // Each fd argument consumes one descriptor from the connection queue.
        decls += std::format("            kamiwayland::OwnedFd {0}{{m_display.take_fd()}};\n", vn);
        decls += std::format("            if (!{0}) s.invalidate();\n", vn);
        call_args += std::format(", std::move({})", vn);
    } else if (arg.type == object && !arg.interface.empty()) {
        decls += std::format("            auto* {} = m_display.read_event_object<{}>(s, {});\n", vn, types.object_type(arg, iface),
                             arg.nullable);
        call_args += ", " + vn;
    } else if (arg.type == array) {
        decls += std::format("            auto {0}_len = read<uint32_t>(s);\n", vn);
        decls += std::format("            std::vector<std::byte> {0};\n", vn);
        decls += std::format("            if (s.try_reserve({0}_len)) {{\n", vn);
        decls += std::format("                {0}.resize({0}_len);\n", vn);
        decls += std::format("                s.read(reinterpret_cast<char*>({0}.data()), static_cast<std::size_t>({0}_len));\n", vn);
        decls += std::format("                s.skip((4u - ({0}_len & 3u)) & 3u);\n", vn);
        decls += "            }\n";
        call_args += std::format(", kamiwayland::Array(std::span<const std::byte>({}))", vn);
    } else if (arg.type == new_id && !arg.interface.empty()) {
        std::string rc = types.object_type(arg, iface);
        decls += std::format("            auto {0}_id = read<uint32_t>(s);\n", vn);
        objects += std::format("            auto {0} = m_display.create_event_object<{1}>({0}_id, m_version);\n"
                               "            if (!{0}) break;\n",
                               vn, rc);
        call_args += std::format(", std::move({})", vn);
    } else if (arg.type == string) {
        if (arg.nullable) {
            decls += std::format("            auto {} = read<std::optional<std::string>>(s);\n", vn);
            call_args += std::format(", {0} ? std::optional<std::string_view>(*{0}) : std::nullopt", vn);
        } else {
            decls += std::format("            auto {} = read<std::string>(s);\n", vn);
            call_args += ", " + vn;
        }
    } else {
        const std::string_view rtype = arg.type == int32 ? "int32_t" : arg.type == fixed ? "kamiwayland::Fixed" : "uint32_t";
        if (!arg.enum_ref.empty()) {
            decls += std::format("            auto {} = static_cast<{}>(read<{}>(s));\n", vn, types.enum_type(arg.enum_ref, iface), rtype);
        } else {
            decls += std::format("            auto {} = read<{}>(s);\n", vn, rtype);
        }
        call_args += ", " + vn;
    }
}

static bool is_selected_action(const kscanner::Interface& iface, const kscanner::Message& event) {
    return (iface.name == "wl_data_offer" || iface.name == "wl_data_source") && event.name == "action";
}

static std::string emit_dispatch_case(const kscanner::Message& ev, const kscanner::Interface& iface, ModuleTypes& types) {
    std::string decls, objects, call_args;
    for (const auto& arg : ev.args)
        emit_dispatch_arg(arg, iface, decls, objects, call_args, types);

    std::string update;
    if (ev.is_destructor) update = "            m_destroyed = true;\n";
    if (iface.name == "wl_registry") {
        if (ev.name == "global")
            update += "            m_globals.push_back({*this, name, interface, version});\n";
        else if (ev.name == "global_remove")
            update += "            std::erase_if(m_globals, [name](const auto& g) { return g.name == name; });\n";
    }

    if (iface.name == "wl_data_offer" && ev.name == "offer") {
        // A handler can reenter dispatch or destroy the offer. Keep its argument
        // in the dispatch frame whenever user code will observe it.
        update += "            if (!on_offer) { m_mime_types.push_back(std::move(mime_type)); break; }\n"
                  "            m_mime_types.push_back(mime_type);\n";
    }
    if (is_selected_action(iface, ev)) update += "            m_selected_action = dnd_action;\n";

    // A malformed length prefix latches SpanReader; deliver nothing rather than
    // call the handler with a truncated or zero-filled value.
    return std::format("        case {0}: {{\n"
                       "{1}"
                       "            if (!s.ok()) break;\n"
                       "{4}"
                       "            on_{2}(*this{3});\n"
                       "            break;\n"
                       "        }}\n",
                       ev.opcode, decls, ev.name, call_args, objects + update);
}

static std::string emit_dispatch(const kscanner::Interface& iface, ModuleTypes& types) {
    if (iface.events.empty()) {
        return "    void dispatch(uint16_t opcode, std::span<const std::byte>) override {\n"
               "        m_display.report_unknown_opcode(interface_name, m_id, opcode);\n"
               "    }\n";
    }

    std::string cases;
    for (const auto& ev : iface.events)
        cases += emit_dispatch_case(ev, iface, types);

    // An unknown signature gives no descriptor count for the next event.
    return std::format("    void dispatch(uint16_t opcode, std::span<const std::byte> payload) override {{\n"
                       "        using kamiwayland::wire::read;\n"
                       "        kamiwayland::wire::SpanReader s(payload);\n"
                       "        switch (opcode) {{\n"
                       "{}"
                       "        default: m_display.report_unknown_opcode(interface_name, m_id, opcode); break;\n"
                       "        }}\n    }}\n",
                       cases);
}

// Wire signatures let diagnostics inspect a message without dispatching callbacks
// or consuming descriptors. An untyped new_id carries its interface and version.
static std::string trace_table(std::string_view name, const std::vector<kscanner::Message>& messages) {
    std::string out = std::format("        static constexpr std::array<TraceMessage, {}> {}{{{{", messages.size(), name);
    for (const auto& msg : messages) {
        std::string signature;
        for (const auto& arg : msg.args) {
            switch (arg.type) {
                case int32:
                    signature += 'i';
                    break;
                case uint32:
                    signature += 'u';
                    break;
                case fixed:
                    signature += 'f';
                    break;
                case string:
                    signature += 's';
                    break;
                case object:
                    signature += 'o';
                    break;
                case new_id:
                    signature += arg.interface.empty() ? "sun" : "n";
                    break;
                case array:
                    signature += 'a';
                    break;
                case fd:
                    signature += 'h';
                    break;
                default:
                    std::abort();
            }
        }
        out += std::format("{{\"{}\", \"{}\"}},", msg.name, signature);
    }
    return out + "}};\n";
}

static std::string emit_interface(const kscanner::Interface& iface, const std::string& pfx, ModuleTypes& types) {
    const std::string cname = class_name(iface.name, pfx);

    // A terminal request may submit work or select between different outcomes.
    // Automatic cleanup needs a single, argument-free destroy or release request.
    auto                     terminal = iface.requests | std::views::filter(&kscanner::Message::is_destructor);
    const kscanner::Message* cleanup = nullptr;
    if (std::ranges::distance(terminal) == 1) {
        const auto& req = *terminal.begin();
        if (req.args.empty() && (req.name == "destroy" || req.name == "release")) cleanup = &req;
    }

    // How many 'h'-type arguments each event carries, indexed by opcode - consulted
    // when an event arrives for an id this client already destroyed locally (see
    // Object::m_event_fd_counts and Display::m_zombies). Omitted (Object's default
    // {}) when no event here carries any fd.
    bool                 any_event_has_fd = false;
    std::vector<uint8_t> fd_counts;
    fd_counts.reserve(iface.events.size());
    for (const auto& ev : iface.events) {
        uint8_t n = 0;
        for (const auto& arg : ev.args)
            if (arg.type == fd) ++n;
        if (n > 0) any_event_has_fd = true;
        fd_counts.push_back(n);
    }

    auto out = comment(iface.documentation, "///");
    if (iface.name == "wl_data_offer")
        out += "/// @note Each offer retains every advertised MIME string until the proxy is destroyed, even without an offer handler.\n";
    out += std::format("class {} final : public kamiwayland::Object {{\npublic:\n", cname);
    out += std::format("    static constexpr std::string_view interface_name    = \"{}\";\n", iface.name);
    out += std::format("    static constexpr uint32_t         interface_version = {};\n", iface.version);
    if (any_event_has_fd) {
        std::string counts;
        for (uint8_t n : fd_counts)
            counts += std::format("{}{}", counts.empty() ? "" : ", ", n);
        out += std::format("    static constexpr std::array<uint8_t, {}> event_fd_counts{{{}}};\n", fd_counts.size(), counts);
        out += std::format("    {}(kamiwayland::Display& d, uint32_t id, uint32_t ver)\n"
                           "        : kamiwayland::Object(d, id, ver, interface_name, event_fd_counts) {{}}\n\n",
                           cname);
    } else {
        out += std::format("    {}(kamiwayland::Display& d, uint32_t id, uint32_t ver)\n"
                           "        : kamiwayland::Object(d, id, ver, interface_name) {{}}\n\n",
                           cname);
    }

    // <request>_since / <event>_since, so an optional one is tested by name, not by
    // literal. Requests and events can share a name; one constant covers both if
    // they agree on the version, otherwise each is qualified so neither is silently
    // dropped.
    {
        std::unordered_map<std::string, uint32_t> ev_since_by_name;
        for (const auto& ev : iface.events)
            if (ev.since > 1) ev_since_by_name[sanitize(ev.name)] = ev.since;

        std::string           sinces;
        std::set<std::string> matched_events;
        for (const auto& req : iface.requests) {
            if (req.since <= 1) continue;
            std::string name = sanitize(req.name);
            auto        it = ev_since_by_name.find(name);
            if (it == ev_since_by_name.end()) {
                sinces += std::format("    static constexpr uint32_t {}_since = {};\n", name, req.since);
            } else if (it->second == req.since) {
                sinces += std::format("    static constexpr uint32_t {}_since = {};\n", name, req.since);
                matched_events.insert(name);
            } else {
                sinces += std::format("    static constexpr uint32_t {}_request_since = {};\n", name, req.since);
                sinces += std::format("    static constexpr uint32_t {}_event_since = {};\n", name, it->second);
                matched_events.insert(name);
            }
        }
        for (const auto& ev : iface.events) {
            if (ev.since <= 1) continue;
            std::string name = sanitize(ev.name);
            if (matched_events.contains(name)) continue;
            sinces += std::format("    static constexpr uint32_t {}_since = {};\n", name, ev.since);
        }
        if (!sinces.empty()) out += sinces + "\n";
    }

    // Declared events, so a client can check its own handler coverage.
    {
        std::string names;
        for (const auto& ev : iface.events)
            names += std::format("{}\"{}\"", names.empty() ? "" : ", ", ev.name);
        out += std::format("    static constexpr std::array<std::string_view, {}> event_names{{{}}};\n\n", iface.events.size(), names);
    }

    for (const auto& en : iface.enums) {
        if (en.name != "error") continue;
        out += "    /// Returns the protocol error name for diagnostics, or an empty view for an unknown code.\n"
               "    [[nodiscard]] std::string_view error_name(uint32_t code) const noexcept override {\n";
        out += "        switch (code) {\n";
        for (const auto& e : en.entries)
            out += std::format("        case {}: return \"{}\";\n", e.value, e.name);
        out += "        default: return {};\n        }\n    }\n\n";
        break;
    }

    for (const auto& req : iface.requests) {
        if (&req == cleanup && req.name == "destroy") continue;
        out += message_comment(req, "    ///");
        int nid = -1;
        for (int i = 0; i < static_cast<int>(req.args.size()); ++i)
            if (req.args[i].type == new_id) {
                nid = i;
                break;
            }
        if (nid >= 0 && req.args[nid].interface.empty())
            out += emit_template_bind(req, iface, types);
        else if (nid >= 0)
            out += emit_factory(req, nid, iface, types);
        else
            out += emit_regular_request(req, iface, types);
    }

    if (cleanup) {
        const auto call = cleanup->name == "release" ? "release()" : request_send(*cleanup, "");
        if (cleanup->name == "destroy") out += message_comment(*cleanup, "    ///");
        out += "    /// @note Retires this proxy and sends the cleanup request when the negotiated version supports it.\n";
        out += "    void destroy() {\n        if (destroyed()) return;\n";
        if (cleanup->since > 1) out += std::format("        if (m_version < {}) {{ retire(); return; }}\n", cleanup->since);
        out += std::format("        {};\n    }}\n    ~{}() override {{ destroy(); }}\n\n", call, cname);
    }

    if (iface.name == "wl_registry")
        out += std::format(
            "    /// Borrows announcements in arrival order. The registry updates this view before invoking its handlers.\n"
            "    /// Reacquire after a global or global_remove event.\n"
            "    [[nodiscard]] std::span<const kamiwayland::GlobalAnnouncement<{}>> globals() const noexcept {{ return m_globals; }}\n\n",
            cname);

    std::string event_state;
    for (const auto& ev : iface.events) {
        if (iface.name == "wl_data_offer" && ev.name == "offer") {
            out += "    /// Borrows the advertised strings in arrival order. Reacquire after the next offer event.\n"
                   "    [[nodiscard]] std::span<const std::string> mime_types() const noexcept { return m_mime_types; }\n";
            event_state += "    std::vector<std::string> m_mime_types;\n";
        }
        if (is_selected_action(iface, ev)) {
            const auto type = ev_cb_type(ev.args.front(), iface, types);
            out += std::format("    /// Latest compositor-selected action, initially none. Updated before the action handler runs.\n"
                               "    [[nodiscard]] {} selected_action() const noexcept {{ return m_selected_action; }}\n",
                               type);
            event_state += std::format("    {} m_selected_action{{}};\n", type);
        }
        out += message_comment(ev, "    ///");
        if (iface.name == "wl_registry" && ev.name == "global") {
            out += std::format("    kamiwayland::GlobalEventHandler<{}> on_global;\n", cname);
            continue;
        }
        std::string sig = cname;
        for (const auto& arg : ev.args)
            sig += ", " + ev_cb_type(arg, iface, types);
        out += std::format("    kamiwayland::ObjectEventHandler<{}> on_{};\n", sig, ev.name);
    }
    if (!iface.events.empty()) out += "\n";

    out += emit_dispatch(iface, types);
    out += std::format("private:\n    const void* proxy_type() const noexcept override {{ return &proxy_tag<{}>; }}\n", cname);
    out += event_state;
    if (iface.name == "wl_registry") out += std::format("    std::vector<kamiwayland::GlobalAnnouncement<{}>> m_globals;\n", cname);
    out += "    TraceMessage trace_message(bool outgoing, uint16_t opcode) const noexcept override {\n";
    out += trace_table("requests", iface.requests);
    out += trace_table("events", iface.events);
    out += "        const auto table = outgoing ? std::span<const TraceMessage>(requests) : std::span<const TraceMessage>(events);\n"
           "        return opcode < table.size() ? table[opcode] : TraceMessage{};\n    }\n";
    out += "};\n\n";
    return out;
}

// wl_display's own one-shot requests (sync -> wl_callback) take the same shape as
// emit_one_shot_factory, but as a free function: there is no Object to own the
// callback, so it goes straight into the Display.
static std::string emit_display_one_shot(const kscanner::Message& req, const InterfaceType& target, ModuleTypes& types) {
    const std::string cls = types.cpp_name(target);
    const auto&       ev = target.definition.events[0];
    const CbSig       sig = event_cb_sig(ev, target.definition, types);

    std::string out;
    out +=
        std::format("inline void {}(kamiwayland::Display& d, std::function<void({})> on_{}) {{\n", sanitize(req.name), sig.types, ev.name);
    out += std::format("    auto obj = d.request_object<{}>({});\n", cls, req.opcode);
    out += std::format("    obj->on_{} = [cb = std::move(on_{})]({}&{}{}) {{\n", ev.name, ev.name, cls, sig.params.empty() ? "" : ", ",
                       sig.params);
    out += std::format("        if (cb) cb({});\n    }};\n", sig.fwd);
    out += "    d.own(std::move(obj));\n}\n\n";
    return out;
}

static std::string emit_display_helpers(const kscanner::Interface& display_iface, const std::string& pfx, ModuleTypes& types) {
    std::string out;
    for (const auto& en : display_iface.enums)
        out += emit_enum(en, display_iface, pfx);

    for (const auto& req : display_iface.requests) {
        int nid = -1;
        for (int i = 0; i < static_cast<int>(req.args.size()); ++i)
            if (req.args[i].type == new_id) {
                nid = i;
                break;
            }
        if (nid < 0) continue;
        out += message_comment(req, "///");
        const auto& target = types.lookup(req.args[nid].interface, display_iface);
        if (one_shot(target.definition)) {
            out += "/// @note The display owns the pending handler until completion or display destruction.\n";
            out += emit_display_one_shot(req, target, types);
            continue;
        }
        const std::string ret = types.cpp_name(target);
        out += std::format("inline std::unique_ptr<{}> {}(kamiwayland::Display& d) {{\n", ret, sanitize(req.name));
        out += std::format("    return d.request_object<{}>({});\n", ret, req.opcode);
        out += "}\n\n";
    }
    return out;
}

namespace kscanner {

static std::string emit_module(const ProtocolModule& module, const InterfaceTypes& interfaces) {
    const auto& [ns, proto] = module;
    const auto  pfx = find_prefix(proto);
    ModuleTypes types{interfaces, ns, {}};

    auto sorted = topo_sort(proto);

    std::string out;
    out += "using std::uint8_t;\nusing std::uint16_t;\nusing std::uint32_t;\nusing std::int32_t;\n\n";
    out += comment(proto.documentation, "///");
    out += std::format("export namespace {} {{\n\n", ns);

    for (size_t i : sorted) {
        if (proto.interfaces[i].name == "wl_display") continue;
        out += std::format("class {};\n", class_name(proto.interfaces[i].name, pfx));
    }
    out += "\n";

    for (size_t i : sorted) {
        if (proto.interfaces[i].name == "wl_display") continue;
        for (const auto& en : proto.interfaces[i].enums)
            out += emit_enum(en, proto.interfaces[i], pfx);
    }

    for (size_t i : sorted) {
        if (proto.interfaces[i].name == "wl_display") continue;
        out += emit_interface(proto.interfaces[i], pfx, types);
    }

    for (const auto& iface : proto.interfaces) {
        if (iface.name != "wl_display") continue;
        out += emit_display_helpers(iface, pfx, types);
    }

    out += std::format("}} // namespace {}\n", ns);

    auto header = comment(proto.copyright, "//");
    header += std::format("export module {};\nimport kamiwayland;\nimport std;\n", ns);
    for (const auto& dependency : types.imports)
        header += std::format("import {};\n", dependency);
    return header + "\n" + out;
}

void generate(std::span<const ProtocolModule> modules, const std::filesystem::path& outdir) {
    InterfaceTypes        interfaces;
    std::set<std::string> names;
    for (const auto& [name, proto] : modules) {
        if (!names.insert(name).second) {
            std::println(std::cerr, "generate: duplicate module name '{}'", name);
            std::exit(1);
        }
        const auto prefix = find_prefix(proto);
        for (const auto& iface : proto.interfaces) {
            auto [it, inserted] = interfaces.try_emplace(iface.name, name, class_name(iface.name, prefix), iface);
            if (!inserted) {
                std::println(std::cerr, "generate: interface '{}' is declared by both {} and {}", iface.name, it->second.module, name);
                std::exit(1);
            }
        }
    }

    std::vector<std::string> sources;
    for (const auto& module : modules)
        sources.push_back(emit_module(module, interfaces));
    for (auto [module, source] : std::views::zip(modules, sources)) {
        auto          path = outdir / (module.name + ".cppm");
        std::ofstream file(path);
        if (!(file << source)) {
            std::println(std::cerr, "generate: cannot write {}", path.string());
            std::exit(1);
        }
    }
}

} // namespace kscanner
