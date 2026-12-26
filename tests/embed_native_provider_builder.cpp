/* Test/build helper: compile an embedded .skie image to a relocatable LLVM
 * object and emit a C++ binding object source that references the generated
 * provider globals and registers the image with the embedded engine. */
#include "aot_compile.h"
#include "embed_image.h"
#include "vm.h"

#include <array>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace {

std::string c_string(const std::string &text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20 || c >= 0x7f) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\x%02x", c);
                    out += buffer;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out += "\"";
    return out;
}

void write_byte_array(std::ostream &out, const char *name,
                      const std::string &bytes) {
    out << "static const unsigned char " << name << "[] = {\n";
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i % 16 == 0)
            out << "    ";
        out << "0x" << std::hex << (static_cast<unsigned>(
                     static_cast<unsigned char>(bytes[i])))
            << std::dec;
        if (i + 1 != bytes.size())
            out << ", ";
        if (i % 16 == 15)
            out << "\n";
    }
    if (!bytes.empty() && bytes.size() % 16 != 0)
        out << "\n";
    out << "};\n";
}

void write_code_id_array(
    std::ostream &out, const char *name,
    const std::vector<std::array<std::uint8_t, 16>> &ids) {
    out << "static const unsigned char " << name << "[" << ids.size()
        << "][16] = {\n";
    for (const std::array<std::uint8_t, 16> &id : ids) {
        out << "    {";
        for (std::size_t i = 0; i < id.size(); ++i) {
            out << "0x" << std::hex << static_cast<unsigned>(id[i])
                << std::dec;
            if (i + 1 != id.size())
                out << ", ";
        }
        out << "},\n";
    }
    out << "};\n";
}

} // namespace

int main(int argc, char **argv) {
    struct vm_shutdown_guard {
        ~vm_shutdown_guard() { ski_vm_shutdown(); }
    } shutdown_guard;
    if (argc < 4 || argc > 5) {
        std::fprintf(stderr,
                     "usage: %s <image.skie> <provider.o> <binding.cpp> "
                     "[entry]\n",
                     argc > 0 ? argv[0] : "embed_native_provider_builder");
        return 2;
    }
    const std::string image_path = argv[1];
    const std::string object_path = argv[2];
    const std::string binding_path = argv[3];
    const std::string entry_override = argc == 5 ? argv[4] : std::string();

    ski::bc::store::embed_image image;
    ski::bc::store::embed_error embed_error;
    const ski::bc::store::embed_runtime_profile expected =
        ski::bc::store::current_embed_runtime_profile();
    if (!ski::bc::store::read_embed_image_file(image_path, expected, image,
                                               embed_error, true)) {
        std::fprintf(stderr, "%s: %s\n", image_path.c_str(),
                     embed_error.message.c_str());
        return 1;
    }

    ski::aot::native_compile_result compiled;
    std::string compile_error;
    if (!ski::aot::compile_embed_image_to_native(image, compiled,
                                                 compile_error)) {
        std::fprintf(stderr, "%s: %s\n", image_path.c_str(),
                     compile_error.c_str());
        return 1;
    }

    {
        std::ofstream object_out(object_path, std::ios::binary | std::ios::trunc);
        if (!object_out) {
            std::fprintf(stderr, "cannot write provider object: %s\n",
                         object_path.c_str());
            return 1;
        }
        object_out.write(compiled.object_bytes.data(),
                         static_cast<std::streamsize>(
                             compiled.object_bytes.size()));
    }

    std::string image_bytes;
    {
        std::ifstream input(image_path, std::ios::binary);
        if (!input) {
            std::fprintf(stderr, "cannot read image bytes: %s\n",
                         image_path.c_str());
            return 1;
        }
        image_bytes.assign((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    }

    const std::string default_entry =
        !entry_override.empty() ? entry_override : image.entry_name;
    const std::string source_name = image.source_name;
    std::ofstream out(binding_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::fprintf(stderr, "cannot write binding source: %s\n",
                     binding_path.c_str());
        return 1;
    }
    out << "/* Generated by embed_native_provider_builder. */\n";
    out << "#include \"ski_engine_embed.h\"\n";
    out << "#include \"aot_provider.h\"\n\n";
    out << "extern \"C\" ski_aot_entry_table ski_aot_entry_table;\n";
    out << "extern \"C\" ski_aot_manifest ski_aot_manifest;\n\n";
    write_byte_array(out, "kEmbeddedImageBytes", image_bytes);
    if (!compiled.entry_ids.empty())
        write_code_id_array(out, "kEntryCodeIds", compiled.entry_ids);
    if (!compiled.module_ids.empty())
        write_code_id_array(out, "kModuleCodeIds", compiled.module_ids);
    out << "\nstatic const ski_engine_embedded_native_provider kProvider = {\n";
    out << "    SKI_ENGINE_EMBEDDED_NATIVE_PROVIDER_VERSION,\n";
    out << "    &ski_aot_entry_table,\n";
    out << "    &ski_aot_manifest,\n";
    if (compiled.entry_ids.empty())
        out << "    nullptr, 0,\n";
    else
        out << "    kEntryCodeIds, " << compiled.entry_ids.size() << ",\n";
    if (compiled.module_ids.empty())
        out << "    nullptr, 0,\n";
    else
        out << "    kModuleCodeIds, " << compiled.module_ids.size() << ",\n";
    out << "};\n\n";
    out << "static const ski_engine_embedded_image kEmbeddedImage = {\n";
    out << "    SKI_ENGINE_EMBEDDED_IMAGE_VERSION,\n";
    out << "    SKI_ENGINE_LEVEL_NATIVE,\n";
    out << "    kEmbeddedImageBytes,\n";
    out << "    sizeof(kEmbeddedImageBytes),\n";
    if (default_entry.empty())
        out << "    nullptr,\n";
    else
        out << "    " << c_string(default_entry) << ",\n";
    if (source_name.empty())
        out << "    nullptr,\n";
    else
        out << "    " << c_string(source_name) << ",\n";
    out << "    &kProvider,\n";
    out << "};\n\n";
    out << "namespace {\n";
    out << "struct SkiEmbeddedImageRegistrar {\n";
    out << "    SkiEmbeddedImageRegistrar() {\n";
    out << "        ski_embed_register_image(&kEmbeddedImage);\n";
    out << "    }\n";
    out << "};\n";
    out << "SkiEmbeddedImageRegistrar g_ski_embedded_image_registrar;\n";
    out << "} // namespace\n";
    if (!out) {
        std::fprintf(stderr, "failed to write binding source: %s\n",
                     binding_path.c_str());
        return 1;
    }
    return 0;
}
