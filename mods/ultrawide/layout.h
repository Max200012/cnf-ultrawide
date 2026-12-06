// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

struct ImageSection {
    std::uint32_t rva = 0;
    std::uint32_t size = 0;

    bool contains(std::uint32_t start, std::size_t length = 1) const {
        return start >= rva && length <= size && start - rva <= size - length;
    }
};

struct MappedImage {
    Byte* base;
    const IMAGE_NT_HEADERS64* header = nullptr;

    explicit MappedImage(Byte* image) : base(image) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < static_cast<LONG>(sizeof(*dos)) ||
            dos->e_lfanew > 0x1000) return;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature == IMAGE_NT_SIGNATURE && nt->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
            nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) header = nt;
    }

    ImageSection section(const char* name) const {
        if (!header) return {};
        const auto* section = IMAGE_FIRST_SECTION(header);
        for (WORD i = 0; i < header->FileHeader.NumberOfSections; ++i, ++section) {
            if (std::strncmp(reinterpret_cast<const char*>(section->Name), name, IMAGE_SIZEOF_SHORT_NAME) == 0) {
                return {section->VirtualAddress, section->Misc.VirtualSize};
            }
        }
        return {};
    }

    template<class T>
    T read(std::uint32_t rva) const {
        T value;
        std::memcpy(&value, base + rva, sizeof(value));
        return value;
    }

    std::uint32_t relative_target(std::uint32_t field) const {
        return field + 4u + static_cast<std::uint32_t>(read<std::int32_t>(field));
    }
};

std::vector<std::uint32_t> find_matches(const MappedImage& image, ImageSection section, const char* signature) {
    std::vector<int> pattern;
    for (const char* p = signature; *p; p += 2) {
        if (*p == ' ') ++p;
        if (*p == '?') {
            pattern.push_back(-1);
        } else {
            const char byte[]{p[0], p[1], '\0'};
            pattern.push_back(static_cast<int>(std::strtoul(byte, nullptr, 16)));
        }
    }
    std::vector<std::uint32_t> matches;
    if (pattern.empty() || pattern.front() < 0 || section.size < pattern.size()) return matches;
    const Byte* cursor = image.base + section.rva;
    const Byte* end = cursor + section.size - pattern.size() + 1;
    while (cursor < end) {
        const auto* candidate = static_cast<const Byte*>(std::memchr(cursor, pattern.front(), end - cursor));
        if (!candidate) break;
        if (std::equal(pattern.begin(), pattern.end(), candidate, [](int expected, Byte actual) {
            return expected < 0 || expected == actual;
        })) {
            matches.push_back(static_cast<std::uint32_t>(candidate - image.base));
        }
        cursor = candidate + 1;
    }
    return matches;
}

std::uint32_t find_unique(const MappedImage& image, ImageSection section, const char* signature, const char* name) {
    const auto matches = find_matches(image, section, signature);
    if (matches.size() == 1) return matches.front();
    std::fprintf(stderr, "cnf-ultrawide: %s has %zu signature matches (expected one)\n", name, matches.size());
    return 0;
}

// A host site that larp v2026.12.06-amd-4.5 changed: found when unique, else 0 without a message. The
// features built on it stay off until the site is ported (see resolve_host_layout).
std::uint32_t find_optional(const MappedImage& image, ImageSection section, const char* signature) {
    const auto matches = find_matches(image, section, signature);
    return matches.size() == 1 ? matches.front() : 0;
}

struct GameLayout {
    std::uint32_t settings_copy, sdr_mode, aspect_operand, map_center, map_set_active;
    std::array<std::uint32_t, 5> camera_calls;
    std::uint32_t script_threads = 0;
    std::uint32_t script_thread_count = 0;
    std::array<std::uint32_t, 2> photo_capture_aspect{};
    std::uint32_t ui_safe_area_branch = 0;
};

void resolve_script_threads(const MappedImage& image, GameLayout& result) {
    const auto text = image.section(".text");
    const auto data = image.section(".data");
    // Locate the list through SCRIPT_THREAD_ITERATOR_GET_NEXT_THREAD_ID and
    // confirm the script hash field against the implementation of GET_HASH_OF_THREAD.
    const auto iterator = find_unique(image, text,
        "8B 0D ?? ?? ?? ?? 0F B7 15 ?? ?? ?? ?? 31 C0 39 D1 7D ?? 48 8B 15 ?? ?? ?? ?? 89 C9 "
        "48 8B 0C CA 83 B9 48 03 00 00 00 75 ?? 8B 0D ?? ?? ?? ?? 0F B7 15 ?? ?? ?? ?? FF C1 "
        "89 0D ?? ?? ?? ?? EB ?? 8A 91 44 03 00 00 80 FA 04",
        "game script thread list");
    const auto hash_field = find_unique(image, text,
        "8A 80 44 03 00 00 3C 06 74 0F 8B 4C 24 2C E8 ?? ?? ?? ?? 8B B0 B8 02 00 00 89 F0 48 83 C4 30 5E C3",
        "game script thread hash");
    if (!iterator || !hash_field) return;
    const auto count = image.relative_target(iterator + 9);
    const auto threads = image.relative_target(iterator + 22);
    if (data.contains(count, sizeof(std::uint16_t)) && data.contains(threads, sizeof(std::uintptr_t)) &&
        count == threads + sizeof(std::uintptr_t)) {
        result.script_threads = threads;
        result.script_thread_count = count;
    } else {
        std::fputs("cnf-ultrawide: game script thread array was not recognized\n", stderr);
    }
}

void resolve_photo_capture(const MappedImage& image, std::uint32_t original_aspect, GameLayout& result) {
    // The photo capture pass compares the live display dimensions with a fixed 16:9 frame.
    const auto crop = find_unique(image, image.section(".text"),
        "C5 F2 2A 05 ?? ?? ?? ?? C4 E2 79 18 15 ?? ?? ?? ?? C5 FB 10 1D ?? ?? ?? ?? "
        "C5 C0 57 FF C5 F2 2A 0D ?? ?? ?? ?? C5 FA 5E C1 C5 FA 10 0D ?? ?? ?? ?? C5 F2 5C C8 "
        "C5 F0 57 D2 C5 EA 5F C9 C5 F2 5A C9 C5 F9 2E D9 73 5A C5 F8 2E 05 ?? ?? ?? ?? 76 19",
        "game photo capture framing");
    if (!crop) return;
    const auto first = crop + 0x2d;
    const auto second = crop + 0x4b;
    if (image.relative_target(first) == original_aspect && image.relative_target(second) == original_aspect) {
        result.photo_capture_aspect = {first, second};
    } else {
        std::fputs("cnf-ultrawide: game photo capture did not reference the expected aspect constant\n", stderr);
    }
}

bool resolve_game_layout(const MappedImage& image, GameLayout& result, bool fit_ui_in_compositor) {
    const auto text = image.section(".text");
    const auto data = image.section(".rdata");
    result.settings_copy = find_unique(image, text,
        "C5 FC 11 86 38 06 00 00 C5 F8 77 E8 ?? ?? ?? ?? 8B 87 80 06 00 00 89 86 80 06 00 00",
        "game settings copy");
    const auto modes = find_unique(image, data,
        "80 07 00 00 38 04 00 00 3C 00 00 00 01 00 00 00 00 0A 00 00 A0 05 00 00 3C 00 00 00 01 00 00 00 "
        "00 0F 00 00 70 08 00 00 3C 00 00 00 01 00 00 00", "game SDR modes");
    const auto aspect = find_unique(image, text,
        "C5 C2 59 0D ?? ?? ?? ?? C5 F2 5E F8 C5 F8 2E 3D ?? ?? ?? ?? 72 25 C5 FA 10 05",
        "game camera aspect operand");
    result.map_center = find_unique(image, text,
        "56 57 48 83 EC 48 48 89 CE 48 8B 49 30 E8 ?? ?? ?? ?? 48 8D 7C 24 28 "
        "48 8D 90 C0 01 00 00 48 89 F9 E8 ?? ?? ?? ?? 48 83 3F 00 74 1A C4 E2 79 18 05",
        "game map center");
    result.map_set_active = find_unique(image, text,
        "48 81 C1 59 01 00 00 45 31 C0 E9 ?? ?? ?? ?? CC 56 57 53 48 83 EC 30 48 89 CF 48 8B 49 30 48 89 D6",
        "game map cursor active");
    constexpr const char* cameras[]{
        "E8 ?? ?? ?? ?? C5 7A 10 43 30 C5 F8 28 F8 C5 7A 10 4B 34 C5 BA 59 05",
        "E8 ?? ?? ?? ?? 4C 8B B7 D0 02 00 00 8B 87 B8 03 00 00 C5 F8 28 C8 C5 F2 59 0D",
        "E8 ?? ?? ?? ?? C5 7A 10 4E 70 48 8B 96 68 02 00 00 48 8D BC 24 90 00 00 00 C5 F8 28 F0",
        "E8 ?? ?? ?? ?? 48 8B 86 D0 02 00 00 48 8B 0D ?? ?? ?? ?? C5 FA 10 66 70 C5 FA 10 2D",
        "E8 ?? ?? ?? ?? C5 F8 28 F0 E8 ?? ?? ?? ?? 84 C0 75 15 C5 F8 28 C6 E8 ?? ?? ?? ?? C5 C2 59 0D",
    };
    for (std::size_t i = 0; i < result.camera_calls.size(); ++i) {
        result.camera_calls[i] = find_unique(image, text, cameras[i], "game camera call");
    }
    if (!result.settings_copy || !modes || !aspect || !result.map_center || !result.map_set_active ||
        std::any_of(result.camera_calls.begin(), result.camera_calls.end(), [](auto call) { return !call; })) return false;
    result.sdr_mode = modes + 32;
    result.aspect_operand = aspect + 4;
    resolve_script_threads(image, result);
    const auto original_constant = image.relative_target(result.aspect_operand);
    resolve_photo_capture(image, original_constant, result);
    if (fit_ui_in_compositor) {
        // The game can narrow the UI's normalized rectangle before CNF presents it.
        const auto clamp = find_unique(image, text,
            "C5 F2 2A 05 ?? ?? ?? ?? C5 F2 2A 0D ?? ?? ?? ?? C5 FA 5E C1 C5 F8 2E 05 ?? ?? ?? ?? "
            "76 2C C5 FA 10 0D ?? ?? ?? ?? C5 F2 5E C0 C5 FA 10 0D ?? ?? ?? ?? C5 F2 5C D0 "
            "C5 FA 58 C1 C5 FA 11 15 ?? ?? ?? ?? C5 FA 11 05 ?? ?? ?? ?? 48 83 C4 28 5F 5E C3",
            "game UI safe area");
        if (clamp && image.relative_target(clamp + 24) == original_constant &&
            image.relative_target(clamp + 62) + 8 == image.relative_target(clamp + 70)) {
            result.ui_safe_area_branch = clamp + 28;
        } else if (clamp) {
            std::fputs("cnf-ultrawide: game UI safe area operands did not match\n", stderr);
        }
    }
    const auto original_aspect = image.relative_target(result.camera_calls.front() + 1);
    return data.contains(original_constant, sizeof(float)) && image.read<float>(original_constant) == 16.0f / 9.0f &&
        text.contains(original_aspect, 9) && image.read<Byte>(original_aspect + 8) == 0xc3 &&
        std::all_of(result.camera_calls.begin(), result.camera_calls.end(), [&](auto call) {
            return image.relative_target(call + 1) == original_aspect;
        });
}

struct HostLayout {
    std::uint32_t composite, mouse_normalize, controller, presenter, output_mode, menu_state;
    std::uint32_t map_update, map_resume, map_controller_path, mouse_xy, mouse_active, map_helpers;
    bool composite_arguments_verified = false;
    bool composite_draw_verified = false;
    bool map_verified = false; // map update, resume and cursor found and consistent
    bool presenter_v45 = false, controller_v45 = false; // larp 4.5's register allocation and frame size
    // larp 4.5: the RSSetViewports site of a plane, with the viewport, the plane's resource and the
    // blend flag in CNF's frame. composite_v45 is set when they were all recognized.
    bool composite_v45 = false;
    // Where CNF keeps a plane's state in its frame (RBP): the render target's CPU handle, the pipeline,
    // the viewport (later the scissor), the blend flag, the plane's resource and its format. The
    // defaults are larp before 4.5. larp 4.5 also binds 3 root constants (root parameter 1).
    std::uint32_t frame_rtv = 0x270, frame_pipeline = 0x2c0, frame_viewport = 0x298, frame_blend = 0x2cf,
                  frame_plane = 0x348, frame_format = 0x350, frame_constants = 0;
    std::uint32_t root_signature = 0; // CNF's compositor root signature pointer, for the overlay probe.
    // CNF's ring of 64 shader-visible descriptors for planes: its counter, the descriptor size and the
    // ring's CPU and GPU starts. The GPU HUD layout takes its own slots from it.
    std::uint32_t ring_counter = 0, ring_increment = 0, ring_cpu = 0, ring_gpu = 0;
    ImageSection read_only_data;
};

// CNF's state for a plane, set just before its viewport: the root signature (a global), the
// pipeline at [rbp+0x2c0], the plane's descriptor table in r15 and the target's RTV at [rbp+0x270].
constexpr std::size_t composite_state_size = 0x88;
constexpr std::uint32_t composite_ring_window = 0x200;
constexpr const char* composite_ring_signature =
    "BB 01 00 00 00 F0 0F C1 1D ?? ?? ?? ?? 8B 85 50 03 00 00 83 E3 3F 89 45 A8 48 B8 04 00 00 00 88 16 00 00 "
    "48 89 45 AC F2 0F 10 05 ?? ?? ?? ?? 0F 11 45 B8 4C 8B 25 ?? ?? ?? ?? 0F AF 1D ?? ?? ?? ?? "
    "4C 8B 3D ?? ?? ?? ?? 49 01 DF";
constexpr const char* composite_state_signature =
    "48 8B 07 48 8B 15 ?? ?? ?? ?? 48 89 F9 FF 90 F0 00 00 00 48 8B 07 48 89 F9 48 8B 9D C0 02 00 00 "
    "48 89 DA FF 90 C8 00 00 00 48 8B 07 48 89 F9 31 D2 4D 89 F8 FF 90 00 01 00 00 48 8B 07 "
    "48 C7 44 24 20 00 00 00 00 4C 8D 85 70 02 00 00 48 89 F9 BA 01 00 00 00 45 31 C9 FF 90 70 01 00 00 "
    "44 89 F0 F3 48 0F 2A C0 89 F0 F3 48 0F 2A C8 48 C7 85 98 02 00 00 00 00 00 00 "
    "F3 0F 11 85 A0 02 00 00 F3 0F 11 8D A4 02 00 00";

// What follows CNF's RSSetViewports call for a plane: the scissor, the topology and the draw of a
// fullscreen triangle. The HUD layout replaces the whole sequence and draws the UI plane in strips.
constexpr std::size_t composite_viewport_size = 40;
constexpr std::size_t composite_draw_size = 130;
constexpr Byte composite_draw_tail[composite_draw_size - composite_viewport_size]{
    0x48, 0xc7, 0x85, 0x98, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,   // mov qword [rbp+0x298], 0
    0x4c, 0x89, 0xb5, 0xa0, 0x02, 0x00, 0x00,                           // mov [rbp+0x2a0], r14
    0x48, 0x8b, 0x07, 0x4c, 0x8d, 0x85, 0x98, 0x02, 0x00, 0x00,         // mov rax, [rdi]; lea r8, [rbp+0x298]
    0x48, 0x89, 0xf9, 0xba, 0x01, 0x00, 0x00, 0x00,                     // mov rcx, rdi; mov edx, 1
    0xff, 0x90, 0xb0, 0x00, 0x00, 0x00,                                 // call RSSetScissorRects
    0x48, 0x8b, 0x07, 0x48, 0x89, 0xf9, 0xba, 0x04, 0x00, 0x00, 0x00,   // mov rax, [rdi]; mov rcx, rdi; mov edx, 4
    0xff, 0x90, 0xa0, 0x00, 0x00, 0x00,                                 // call IASetPrimitiveTopology
    0x48, 0x8b, 0x07, 0xc7, 0x44, 0x24, 0x20, 0x00, 0x00, 0x00, 0x00,   // mov rax, [rdi]; mov dword [rsp+0x20], 0
    0x48, 0x89, 0xf9, 0xba, 0x03, 0x00, 0x00, 0x00,                     // mov rcx, rdi; mov edx, 3
    0x41, 0xb8, 0x01, 0x00, 0x00, 0x00, 0x45, 0x31, 0xc9,               // mov r8d, 1; xor r9d, r9d
    0xff, 0x50, 0x60,                                                   // call DrawInstanced
};

// larp 4.5: what follows the viewport: the scissor from the packed target size in r15, the topology
// and the draw. The HUD layout replaces it (with the viewport, 130 bytes) like before 4.5.
constexpr Byte composite_draw_tail_v45[composite_draw_size - composite_viewport_size]{
    0x48, 0xc7, 0x85, 0xb0, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,   // mov qword [rbp+0x2b0], 0
    0x4c, 0x89, 0xbd, 0xb8, 0x02, 0x00, 0x00,                           // mov [rbp+0x2b8], r15
    0x48, 0x8b, 0x07, 0x4c, 0x8d, 0x85, 0xb0, 0x02, 0x00, 0x00,         // mov rax, [rdi]; lea r8, [rbp+0x2b0]
    0x48, 0x89, 0xf9, 0xba, 0x01, 0x00, 0x00, 0x00,                     // mov rcx, rdi; mov edx, 1
    0xff, 0x90, 0xb0, 0x00, 0x00, 0x00,                                 // call RSSetScissorRects
    0x48, 0x8b, 0x07, 0x48, 0x89, 0xf9, 0xba, 0x04, 0x00, 0x00, 0x00,   // mov rax, [rdi]; mov rcx, rdi; mov edx, 4
    0xff, 0x90, 0xa0, 0x00, 0x00, 0x00,                                 // call IASetPrimitiveTopology
    0x48, 0x8b, 0x07, 0xc7, 0x44, 0x24, 0x20, 0x00, 0x00, 0x00, 0x00,   // mov rax, [rdi]; mov dword [rsp+0x20], 0
    0x48, 0x89, 0xf9, 0xba, 0x03, 0x00, 0x00, 0x00,                     // mov rcx, rdi; mov edx, 3
    0x41, 0xb8, 0x01, 0x00, 0x00, 0x00, 0x45, 0x31, 0xc9,               // mov r8d, 1; xor r9d, r9d
    0xff, 0x50, 0x60,                                                   // call DrawInstanced
};

// larp 4.5: the draw after the viewport, CNF's root signature, root constants and descriptor ring.
void resolve_composite_v45(const MappedImage& image, ImageSection body, std::uint32_t site, HostLayout& result) {
    const auto data = image.section(".data");
    result.composite_draw_verified = std::memcmp(image.base + site + composite_viewport_size,
        composite_draw_tail_v45, sizeof(composite_draw_tail_v45)) == 0;
    if (!result.composite_draw_verified) {
        std::fputs("cnf-ultrawide: CNF compositor draw was not recognized; the HUD stays at 16:9\n", stderr);
        return;
    }
    // SetGraphicsRootSignature(global); SetPipelineState([rbp+0x2d8]); SetGraphicsRootDescriptorTable(0, r14).
    const auto state = find_matches(image, body,
        "48 8B 15 ?? ?? ?? ?? 48 89 F9 FF 90 F0 00 00 00 48 8B 07 48 89 F9 48 8B 95 D8 02 00 00 "
        "FF 90 C8 00 00 00 48 8B 07 48 89 F9 31 D2 4D 89 F0 FF 90 00 01 00 00");
    // SetGraphicsRoot32BitConstants(1, 3, [rbp+0x260], 0).
    const auto constants = find_matches(image, body,
        "4C 8D 8D 60 02 00 00 48 89 F9 BA 01 00 00 00 41 B8 03 00 00 00 FF 90 20 01 00 00");
    // OMSetRenderTargets(1, [rbp+0x280], FALSE, nullptr).
    const auto target = find_matches(image, body,
        "4C 8D 85 80 02 00 00 48 89 F9 BA 01 00 00 00 45 31 C9 FF 90 70 01 00 00");
    const auto root = state.size() == 1 ? image.relative_target(state.front() + 3) : 0;
    if (root && data.contains(root, sizeof(std::uintptr_t)) && constants.size() == 1 && target.size() == 1) {
        result.root_signature = root;
        result.frame_constants = 0x260;
    } else {
        std::fputs("cnf-ultrawide: CNF compositor state was not recognized; the HUD stays at 16:9\n", stderr);
        result.composite_draw_verified = false;
        return;
    }
    // The plane's slot: lock xadd [counter], r14d; imul r14d, [increment]; r9 = [cpu] + r14; r14 += [gpu].
    const auto ring = find_matches(image, body,
        "41 BE 01 00 00 00 F0 44 0F C1 35 ?? ?? ?? ?? 48 8B 95 C8 03 00 00 41 83 E6 3F 89 45 A8 "
        "48 B8 04 00 00 00 88 16 00 00 48 89 45 AC F2 0F 10 05 ?? ?? ?? ?? 44 0F AF 35 ?? ?? ?? ?? "
        "4C 8B 0D ?? ?? ?? ?? 4D 01 F1 4C 03 35 ?? ?? ?? ??");
    if (ring.size() == 1) {
        const auto at = ring.front();
        result.ring_counter = image.relative_target(at + 11);
        result.ring_increment = image.relative_target(at + 55);
        result.ring_cpu = image.relative_target(at + 62);
        result.ring_gpu = image.relative_target(at + 72);
        if (!data.contains(result.ring_counter, 4) || !data.contains(result.ring_increment, 4) ||
            !data.contains(result.ring_cpu, 8) || !data.contains(result.ring_gpu, 8)) {
            result.ring_counter = 0;
        }
    }
    if (!result.ring_counter) {
        // The plane's descriptor table is found through the ring: without it there is no HUD layout.
        std::fputs("cnf-ultrawide: CNF descriptor ring was not recognized; the HUD stays at 16:9\n", stderr);
        result.composite_draw_verified = false;
    }
}

bool resolve_host_layout(const MappedImage& image, HostLayout& result, bool super_ultrawide) {
    const auto text = image.section(".text");
    const auto data = image.section(".data");
    result.read_only_data = image.section(".rdata");
    // Since larp 4.5 CNF fits a plane of another aspect into the target itself (centered); the old
    // viewport site is gone. Without it the HUD stays at 16:9 in the center.
    result.composite = find_optional(image, text,
        "F2 0F 10 05 ?? ?? ?? ?? F2 0F 11 85 A8 02 00 00 48 8B 07 4C 8D 85 98 02 00 00 "
        "48 89 F9 BA 01 00 00 00 FF 90 A8 00 00 00");
    if (!result.composite) {
        // larp 4.5: movsd xmm0, [depth range]; movsd [rbp+0x2c0], xmm0; RSSetViewports(1, [rbp+0x2b0]).
        // The plane's resource is the 6th argument ([rbp+0x3c8]), the blend flag the 8th, kept at
        // [rbp+0x2e7] by the prologue. Check both in the function before the site.
        const auto site = find_optional(image, text,
            "F2 0F 10 05 ?? ?? ?? ?? F2 0F 11 85 C0 02 00 00 48 8B 07 4C 8D 85 B0 02 00 00 "
            "48 89 F9 BA 01 00 00 00 FF 90 A8 00 00 00");
        if (site && text.contains(site - 0xc00, 0xc00)) {
            const ImageSection body{site - 0xc00, 0xc00};
            const auto blend = find_matches(image, body,
                "44 0F B6 AD D8 03 00 00 44 8B B5 C0 03 00 00 44 89 B5 D4 02 00 00 44 88 AD E7 02 00 00");
            const auto plane = find_matches(image, body, "48 8B 95 C8 03 00 00 41 83 E6 3F");
            if (blend.size() == 1 && plane.size() == 1 && blend.front() < plane.front()) {
                result.composite = site;
                result.composite_v45 = true;
                result.composite_arguments_verified = super_ultrawide;
                result.frame_rtv = 0x280;
                result.frame_pipeline = 0x2d8;
                result.frame_viewport = 0x2b0;
                result.frame_blend = 0x2e7;
                result.frame_plane = 0x3c8;
                result.frame_format = 0x3d0;
                resolve_composite_v45(image, body, site, result);
            }
        }
    }
    if (super_ultrawide && result.composite && !result.composite_v45 && text.contains(result.composite - 0x900, 0x900)) {
        const ImageSection setup{result.composite - 0x900, 0x900};
        const auto arguments = find_matches(image, setup,
            "4C 89 85 48 02 00 00 48 89 95 40 02 00 00 0F B6 B5 58 03 00 00 8B BD 40 03 00 00 "
            "48 89 8D 60 02 00 00 4C 8B 31 89 BD BC 02 00 00 40 88 B5 CF 02 00 00");
        const auto source = find_matches(image, setup,
            "48 8B 95 48 03 00 00 48 8B 12 49 01 DC 4C 8D 45 A8 4D 89 E1 FF 90 90 00 00 00");
        const auto viewport = find_matches(image, setup,
            "48 C7 85 98 02 00 00 00 00 00 00 F3 0F 11 85 A0 02 00 00 F3 0F 11 8D A4 02 00 00");
        result.composite_arguments_verified = arguments.size() == 1 && source.size() == 1 && viewport.size() == 1 &&
            arguments.front() < source.front() && source.front() < viewport.front() &&
            viewport.front() + 27 == result.composite;
        if (!result.composite_arguments_verified) {
            std::fputs("cnf-ultrawide: CNF 32:9 compositor arguments were not recognized\n", stderr);
        }
    }
    if (result.composite && !result.composite_v45 && text.contains(result.composite, composite_draw_size)) {
        result.composite_draw_verified = std::memcmp(image.base + result.composite + composite_viewport_size,
            composite_draw_tail, sizeof(composite_draw_tail)) == 0;
        if (!result.composite_draw_verified) {
            std::fputs("cnf-ultrawide: CNF compositor draw was not recognized; the HUD stays at 16:9\n", stderr);
        }
    }
    if (result.composite_draw_verified && !result.composite_v45 && result.composite > composite_state_size) {
        const ImageSection state{result.composite - static_cast<std::uint32_t>(composite_state_size),
            static_cast<std::uint32_t>(composite_state_size)};
        const auto matches = find_matches(image, state, composite_state_signature);
        const auto root = matches.size() == 1 ? image.relative_target(state.rva + 6) : 0;
        if (root && data.contains(root, sizeof(std::uintptr_t))) {
            result.root_signature = root;
        } else {
            std::fputs("cnf-ultrawide: CNF compositor state was not recognized; gaps are filled only in photo mode\n", stderr);
        }
        const ImageSection window{result.composite - composite_ring_window, composite_ring_window};
        const auto ring = find_matches(image, window, composite_ring_signature);
        if (ring.size() == 1) {
            const auto at = ring.front();
            result.ring_counter = image.relative_target(at + 9);
            result.ring_cpu = image.relative_target(at + 54);
            result.ring_increment = image.relative_target(at + 61);
            result.ring_gpu = image.relative_target(at + 68);
            if (!data.contains(result.ring_counter, 4) || !data.contains(result.ring_increment, 4) ||
                !data.contains(result.ring_cpu, 8) || !data.contains(result.ring_gpu, 8)) {
                result.ring_counter = 0;
            }
        }
        if (!result.ring_counter) {
            std::fputs("cnf-ultrawide: CNF descriptor ring was not recognized; HUD boundaries are placed a few frames late\n", stderr);
        }
    }
    result.mouse_normalize = find_optional(image, text,
        "66 41 0F 6E C4 66 41 0F C4 C7 01 66 0F 61 C0 F3 0F 2A C8 66 0F 72 E0 10 "
        "F3 0F 2A D1 0F 5B C0 0F 14 D1 0F 5E C2");
    // larp 4.5: the same reader with a frame of 0x108 bytes (was 0xE8).
    result.controller = find_optional(image, text,
        "41 56 56 57 53 48 81 EC 08 01 00 00 48 89 54 24 20 48 83 FA 03 0F 87 ?? ?? ?? ?? "
        "45 89 C2 44 2B 54 D1 04 44 0F B6 1C D1");
    result.controller_v45 = result.controller != 0;
    if (!result.controller) {
        result.controller = find_unique(image, text,
            "41 56 56 57 53 48 81 EC E8 00 00 00 48 89 54 24 20 48 83 FA 03 0F 87 ?? ?? ?? ?? "
            "45 89 C2 44 2B 54 D1 04 44 0F B6 1C D1", "CNF controller reader");
    }
    // larp 4.5: the same loop over the planes, now with the sizes in r12d/r15d and the planes at r8.
    result.presenter = find_optional(image, text,
        "45 8B 48 E4 45 8B 50 E8 45 39 E1 45 0F 47 E1 45 39 FA 45 0F 47 FA "
        "45 8B 48 FC 45 8B 10 45 39 E1 45 0F 47 E1 45 39 FA 45 0F 47 FA 48 83 C1 02 49 83 C0 30 "
        "48 39 CA 75 C8 40 F6 C7 01 74 1C 48 8D 0C 49 41 8B 54 CD 0C 41 8B 4C CD 10 44 39 E2 44 0F 47 E2 "
        "44 39 F9 44 0F 47 F9");
    result.presenter_v45 = result.presenter != 0;
    if (!result.presenter) {
        result.presenter = find_unique(image, text,
            "44 8B 42 E4 44 8B 4A E8 41 39 F8 41 0F 47 F8 45 39 F9 45 0F 47 F9 "
            "44 8B 42 FC 44 8B 0A 41 39 F8 41 0F 47 F8 45 39 F9 45 0F 47 F9 48 83 C0 02 48 83 C2 30 "
            "48 39 C1 75 C8 41 F6 C6 01 74 18 48 8D 04 40 8B 4C C6 0C 8B 44 C6 10 39 F9 0F 47 F9 "
            "44 39 F8 44 0F 47 F8", "CNF primary presenter");
    }
    const auto mode = find_unique(image, text,
        "48 BF 00 0F 00 00 70 08 00 00 48 89 7C 24 20 48 8B 05 ?? ?? ?? ?? 48 83 F8 02 "
        "0F 87 ?? ?? ?? ?? 0F B6 15 ?? ?? ?? ?? 0F B6 C2 8D 48 FF", "CNF output descriptor");
    const auto menu_candidates = find_matches(image, text,
        "56 57 53 48 83 EC 40 48 8B 35 ?? ?? ?? ?? 48 85 F6 0F 84 ?? ?? ?? ?? 48 8B 3D ?? ?? ?? ?? "
        "48 85 FF 0F 84 ?? ?? ?? ?? 0F B6 05 ?? ?? ?? ?? 84 C0");
    for (const auto candidate : menu_candidates) {
        const auto frontend = image.relative_target(candidate + 35);
        // CNF has a similar boolean predicate. The string-returning variant loads a label.
        if (!text.contains(frontend, 12) || image.read<Byte>(frontend + 7) != 0x74 ||
            std::memcmp(image.base + frontend + 9, "\x48\x8d\x05", 3) != 0) continue;
        if (result.menu_state) {
            result.menu_state = 0; // ambiguous: leave the menu features off
            break;
        }
        result.menu_state = candidate;
    }
    if (!result.menu_state) {
        // larp 4.5: the same predicate, now starting with `cmp byte [rsi+…], 0; je; lea rax, "frontend"; mov edx, 8`.
        const auto candidate = find_optional(image, text,
            "56 57 53 48 83 EC 40 48 8B 35 ?? ?? ?? ?? 48 85 F6 0F 84 ?? ?? ?? ?? 80 BE ?? ?? ?? ?? 00 "
            "74 ?? 48 8D 05 ?? ?? ?? ?? BA 08 00 00 00");
        const auto label = candidate ? image.relative_target(candidate + 35) : 0;
        if (label && result.read_only_data.contains(label, 8) && std::memcmp(image.base + label, "frontend", 8) == 0) {
            result.menu_state = candidate;
        }
    }
    result.map_update = find_optional(image, text,
        "0F B6 05 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ?? 0F B6 05 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ?? "
        "0F B6 05 ?? ?? ?? ?? 84 C0 74 24 80 BF 59 01 00 00 00 75 1B");
    result.map_resume = find_optional(image, text,
        "0F 85 ?? ?? ?? ?? 44 89 F0 44 09 F8 0F 84 ?? ?? ?? ?? 41 F6 C6 01 0F 84 ?? ?? ?? ?? "
        "0F B6 05 ?? ?? ?? ?? 84 C0 74 24 80 BF 59 01 00 00");
    const auto mouse = find_optional(image, text,
        "C6 83 8B 04 00 00 02 8B 05 ?? ?? ?? ?? 8B 0D ?? ?? ?? ?? 48 C1 E1 20 48 09 C8 48 89 45 D0");
    // The picture needs the presenter, the output mode and the controller reader; the rest is optional.
    if (!result.controller || !result.presenter || !mode || !result.read_only_data.size) return false;
    result.output_mode = mode + 2;
    if (result.map_update && result.map_resume && mouse) {
        result.mouse_active = image.relative_target(result.map_update + 3);
        result.map_helpers = image.relative_target(result.map_update + 18);
        result.map_controller_path = image.relative_target(result.map_update + 11);
        result.mouse_xy = image.relative_target(mouse + 9);
        // Rust places zero-initialized globals in the virtual tail of the writable section.
        result.map_verified = data.contains(result.mouse_active) && data.contains(result.map_helpers) &&
            data.contains(result.mouse_xy, 8) && image.relative_target(mouse + 15) == result.mouse_xy + 4 &&
            result.map_controller_path == result.map_resume + 6 &&
            image.relative_target(result.map_resume + 2) == result.map_update + 15;
    }
    if (!result.map_verified) result.mouse_active = result.map_helpers = result.mouse_xy = 0;
    if (!result.composite) std::fputs("cnf-ultrawide: CNF compositor viewport not found; the HUD is not fitted\n", stderr);
    if (!result.mouse_normalize) std::fputs("cnf-ultrawide: CNF menu mouse position not found; menu mouse left to larp\n", stderr);
    if (!result.menu_state) std::fputs("cnf-ultrawide: CNF menu state not found; no side bars for fullscreen menus\n", stderr);
    if (!result.map_verified) std::fputs("cnf-ultrawide: CNF map mouse not found; map mouse left to larp\n", stderr);
    return true;
}
