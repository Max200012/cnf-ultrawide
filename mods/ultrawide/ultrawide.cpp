// SPDX-License-Identifier: GPL-3.0-or-later
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <guiddef.h>
#include <intrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Byte = std::uint8_t;
#include "layout.h"
#include "overlay_vs.h"
#include "overlay_ps.h"
#include "occupancy_ps.h"
#include "choose_ps.h"
#include "remap_ps.h"

struct DisplayMode {
    std::uint32_t width;
    std::uint32_t height;

    std::uint32_t ui_width() const { return height * 16 / 9; }
    bool super_ultrawide() const { return width == ui_width() * 2; }
};

DisplayMode output{3440, 1440};
HostLayout host_layout{};
std::uint32_t ultrawide_width = 3440; // The 21:9 width of the selected base resolution.
char resolution[] = "3440x1440";
constexpr wchar_t bar_class[] = L"CnfUltrawideBar";
constexpr std::uint32_t camera_stub_offset = 64;
constexpr std::uint32_t aspect_stub_offset = 80;
constexpr std::uint32_t fov_stub_offset = 84;
constexpr std::size_t game_code_size = fov_stub_offset + sizeof(float);

// Values of mods\ultrawide\settings.ini, passed by play.ps1 through the environment.
struct Settings {
    float fov_scale = 1.0f;
    enum class Hud : Byte { ratio, ultrawide } hud = Hud::ratio;
    float hud_aspect = 16.0f / 9.0f; // With Hud::ratio.
    float hud_edge = 0.25f;
    enum class GapFill : Byte { automatic, always, never } gap_fill = GapFill::automatic;
    enum class Seams : Byte { gpu, delayed, fixed } seams = Seams::gpu;
};
Settings settings{};
std::uint32_t hud_width = 0; // In output pixels; ui_width() keeps the HUD at 16:9.
// Where the compositor puts the UI plane, published by the window worker.
enum class HudLayout : Byte {
    centered, // Fullscreen menus, the title and loading screens: the 16:9 plane in the center.
    gameplay, // The HUD in three strips: the corners move out, the center stays.
    photo,    // Photo mode: its panel on the left, its hints on the right, nothing between.
};
std::atomic<HudLayout> hud_layout{HudLayout::centered};

std::string_view trimmed(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}

bool parse_number(std::string_view text, float& value) {
    // from_chars ignores the locale. A decimal comma is accepted as well as a point.
    char buffer[32]{};
    text = trimmed(text);
    if (text.empty() || text.size() >= sizeof(buffer)) return false;
    std::transform(text.begin(), text.end(), buffer, [](char c) { return c == ',' ? '.' : c; });
    const auto end = buffer + text.size();
    const auto [last, error] = std::from_chars(buffer, end, value);
    return error == std::errc{} && last == end && std::isfinite(value);
}

bool parse_aspect(std::string_view text, Settings& result) {
    text = trimmed(text);
    if (text == "21:9") {
        result.hud = Settings::Hud::ultrawide;
        return true;
    }
    float value = 0.0f;
    if (const auto colon = text.find(':'); colon != std::string_view::npos) {
        float width = 0.0f, height = 0.0f;
        if (!parse_number(text.substr(0, colon), width) || !parse_number(text.substr(colon + 1), height) ||
            height <= 0.0f) return false;
        value = width / height;
    } else if (!parse_number(text, value)) {
        return false;
    }
    if (value < 16.0f / 9.0f - 0.001f || value > 6.0f) return false;
    result.hud = Settings::Hud::ratio;
    result.hud_aspect = std::max(value, 16.0f / 9.0f);
    return true;
}

template<class Parse>
void read_setting(const char* variable, const char* name, Parse parse) {
    char value[64]{};
    const DWORD length = GetEnvironmentVariableA(variable, value, sizeof(value));
    if (length == 0) return;
    if (length >= sizeof(value) || !parse(std::string_view(value, length))) {
        std::fprintf(stderr, "cnf-ultrawide: settings.ini %s = %s is not valid; the default is used\n", name, value);
    }
}

void read_settings() {
    read_setting("CNF_ULTRAWIDE_FOV_SCALE", "fov_scale", [](std::string_view text) {
        float value = 0.0f;
        if (!parse_number(text, value) || value < 0.3f || value > 2.0f) return false;
        settings.fov_scale = value;
        return true;
    });
    read_setting("CNF_ULTRAWIDE_HUD_ASPECT", "hud_aspect", [](std::string_view text) {
        return parse_aspect(text, settings);
    });
    read_setting("CNF_ULTRAWIDE_HUD_EDGE", "hud_edge", [](std::string_view text) {
        float value = 0.0f;
        if (!parse_number(text, value) || value < 0.05f || value > 0.45f) return false;
        settings.hud_edge = value;
        return true;
    });
    read_setting("CNF_ULTRAWIDE_HUD_GAP_FILL", "hud_gap_fill", [](std::string_view text) {
        text = trimmed(text);
        if (text == "auto") settings.gap_fill = Settings::GapFill::automatic;
        else if (text == "always") settings.gap_fill = Settings::GapFill::always;
        else if (text == "never") settings.gap_fill = Settings::GapFill::never;
        else return false;
        return true;
    });
    read_setting("CNF_ULTRAWIDE_HUD_SEAMS", "hud_seams", [](std::string_view text) {
        text = trimmed(text);
        if (text == "auto") settings.seams = Settings::Seams::gpu;
        else if (text == "delayed") settings.seams = Settings::Seams::delayed;
        else if (text == "fixed") settings.seams = Settings::Seams::fixed;
        else return false;
        return true;
    });
    const auto requested = settings.hud == Settings::Hud::ultrawide ? ultrawide_width :
        static_cast<std::uint32_t>(std::lround(output.height * settings.hud_aspect));
    hud_width = std::clamp(requested, output.ui_width(), output.width);
    if (hud_width > output.ui_width() && !host_layout.composite_draw_verified) {
        std::fputs("cnf-ultrawide: hud_aspect needs the recognized CNF compositor draw; the HUD stays at 16:9\n", stderr);
        hud_width = output.ui_width();
    }
}

struct HudStrips {
    // Horizontal positions of the UI plane's left, center and right strips, in target pixels.
    std::array<float, 3> origin;      // Left edge of the full 16:9 plane drawn for the strip.
    std::array<float, 3> left, right; // The part of the target each strip covers.
};

HudStrips hud_strips(float full_left, float full_width, float ui_width, float spread_width, float edge_part) {
    // The plane keeps its size: the side strips move out to the HUD width and the center stays.
    const float center = full_left + (full_width - ui_width) * 0.5f;
    const float shift = std::max(0.0f, std::min(spread_width, full_width) - ui_width) * 0.5f;
    const float edge = ui_width * edge_part;
    HudStrips strips{};
    strips.origin = {center - shift, center, center + shift};
    strips.left = {center - shift, center + edge, center + shift + ui_width - edge};
    strips.right = {center - shift + edge, center + ui_width - edge, center + shift + ui_width};
    return strips;
}

// The part of the plane's width each side strip takes, or 0 to keep the plane centered.
float hud_spread() {
    if (hud_width <= output.ui_width()) return 0.0f;
    switch (hud_layout.load(std::memory_order_relaxed)) {
    case HudLayout::gameplay: return settings.hud_edge;
    case HudLayout::photo: return 0.5f;
    default: return 0.0f;
    }
}

Byte* host = nullptr;
Byte* title_image = nullptr;
GameLayout game_layout{};
HMODULE self = nullptr;
using LoadImage = decltype(&LoadLibraryExW);
using GetRawInput = decltype(&GetRawInputData);
LoadImage load_image = nullptr;
GetRawInput get_raw_input = nullptr;
std::atomic<HWND> game_window{nullptr};
bool fullscreen_menu();
enum class InputDevice : Byte { controller, mouse };
std::atomic<InputDevice> last_device{InputDevice::controller};

struct ControllerSample {
    std::uint32_t buttons;
    std::array<float, 6> axes;
};
static_assert(sizeof(ControllerSample) == 28);
using ControllerReader = void (*)(void*, std::size_t, std::uint32_t, std::uint32_t, const ControllerSample*);
ControllerReader read_controller = nullptr;
// push r14; push rsi; push rdi; push rbx; sub rsp, 0xE8 (larp before 4.5) or 0x108 (4.5)
const std::vector<Byte> controller_prologue_old{0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xec, 0xe8, 0x00, 0x00, 0x00};
const std::vector<Byte> controller_prologue_v45{0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xec, 0x08, 0x01, 0x00, 0x00};
const std::vector<Byte>& controller_prologue_for(bool v45) { return v45 ? controller_prologue_v45 : controller_prologue_old; }

struct Patch {
    std::uint32_t rva;
    std::vector<Byte> before;
    std::vector<Byte> after;
};

template<class T>
void append(std::vector<Byte>& dest, T value) {
    const auto* bytes = reinterpret_cast<const Byte*>(&value);
    dest.insert(dest.end(), bytes, bytes + sizeof(value));
}

std::int32_t displacement(std::uint32_t target, std::uint32_t next) {
    return static_cast<std::int32_t>(target) - static_cast<std::int32_t>(next);
}

std::vector<Byte> relative(std::uint32_t target, std::uint32_t next) {
    std::vector<Byte> bytes;
    append(bytes, displacement(target, next));
    return bytes;
}

std::vector<Byte> absolute_jump(std::uintptr_t destination) {
    std::vector<Byte> jump{0x48, 0xb8}; // mov rax, destination; jmp rax
    append(jump, destination);
    jump.insert(jump.end(), {0xff, 0xe0});
    return jump;
}

void set_map_mouse_active(bool active) {
    if (!host_layout.mouse_active) return;
    InterlockedExchange8(reinterpret_cast<volatile char*>(host + host_layout.mouse_active), active);
}

UINT WINAPI track_mouse(HRAWINPUT input, UINT command, LPVOID data, PUINT size, UINT header_size) {
    const UINT read = get_raw_input(input, command, data, size, header_size);
    if (command != RID_INPUT || !data || read == UINT(-1) || read < sizeof(RAWINPUT)) return read;
    const auto& packet = *static_cast<const RAWINPUT*>(data);
    if (packet.header.dwType != RIM_TYPEMOUSE || GET_RAWINPUT_CODE_WPARAM(packet.header.wParam) != RIM_INPUT) return read;
    const auto& mouse = packet.data.mouse;
    constexpr USHORT actions = RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_DOWN |
        RI_MOUSE_BUTTON_4_DOWN | RI_MOUSE_BUTTON_5_DOWN | RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL;
    if (mouse.lLastX != 0 || mouse.lLastY != 0 || (mouse.usButtonFlags & actions)) {
        last_device.store(InputDevice::mouse, std::memory_order_relaxed);
    }
    return read;
}

void track_controller(void* packets, std::size_t slot, std::uint32_t packet, std::uint32_t down,
                      const ControllerSample* current) {
    // Both SDL and XInput reach this reader before CNF merges virtual buttons from the mouse and keyboard.
    thread_local std::array<ControllerSample, 4> previous{};
    if (slot < previous.size()) {
        auto& last = previous[slot];
        bool used = (current->buttons & ~last.buttons) != 0;
        last.buttons = current->buttons;
        for (std::size_t i = 0; i < current->axes.size(); ++i) {
            const float axis = current->axes[i];
            if (std::fabs(axis) < 0.25f) {
                last.axes[i] = 0.0f;
            } else if (std::fabs(axis - last.axes[i]) >= 0.1f) {
                used = true;
                last.axes[i] = axis;
            }
        }
        if (used && last_device.exchange(InputDevice::controller, std::memory_order_relaxed) == InputDevice::mouse) {
            set_map_mouse_active(false);
        }
    }
    read_controller(packets, slot, packet, down, current);
}

bool prepare_controller_reader() {
    const auto& controller_prologue = controller_prologue_for(host_layout.controller_v45);
    if (std::memcmp(host + host_layout.controller, controller_prologue.data(), controller_prologue.size()) != 0) return false;
    auto code = controller_prologue;
    const auto resume = absolute_jump(reinterpret_cast<std::uintptr_t>(host + host_layout.controller + code.size()));
    code.insert(code.end(), resume.begin(), resume.end());
    const auto thunk = VirtualAlloc(nullptr, code.size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!thunk) return false;
    std::memcpy(thunk, code.data(), code.size());
    DWORD old_protection;
    if (!VirtualProtect(thunk, code.size(), PAGE_EXECUTE_READ, &old_protection)) {
        VirtualFree(thunk, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), thunk, code.size());
    read_controller = reinterpret_cast<ControllerReader>(thunk);
    return true;
}

bool write_memory(void* target, const void* bytes, std::size_t length) {
    DWORD old_protection;
    if (!VirtualProtect(target, length, PAGE_EXECUTE_READWRITE, &old_protection)) return false;
    std::memcpy(target, bytes, length);
    DWORD ignored;
    const bool restored = VirtualProtect(target, length, old_protection, &ignored) != FALSE;
    FlushInstructionCache(GetCurrentProcess(), target, length);
    return restored;
}

bool validate_patches(const MappedImage& image, const std::vector<Patch>& patches) {
    for (const Patch& patch : patches) {
        if (patch.before.size() != patch.after.size() ||
            patch.rva >= image.header->OptionalHeader.SizeOfImage ||
            patch.before.size() > image.header->OptionalHeader.SizeOfImage - patch.rva ||
            std::memcmp(image.base + patch.rva, patch.before.data(), patch.before.size()) != 0) {
            std::fprintf(stderr, "cnf-ultrawide: unexpected bytes at RVA %08x\n", patch.rva);
            return false;
        }
    }
    return true;
}

bool apply_patches(Byte* image, const std::vector<Patch>& patches) {
    for (const Patch& patch : patches) {
        if (!write_memory(image + patch.rva, patch.after.data(), patch.after.size())) {
            std::fprintf(stderr, "cnf-ultrawide: could not write RVA %08x\n", patch.rva);
            return false;
        }
    }
    return true;
}

bool select_output_mode() {
    char aspect[sizeof("32:9")]{};
    const DWORD aspect_length = GetEnvironmentVariableA("CNF_ULTRAWIDE_ASPECT_RATIO", aspect, sizeof(aspect));
    const bool double_width = aspect_length == 4 && std::strcmp(aspect, "32:9") == 0;
    if (aspect_length != 0 && !double_width && (aspect_length != 4 || std::strcmp(aspect, "21:9") != 0)) {
        std::fputs("cnf-ultrawide: unsupported aspect ratio\n", stderr);
        return false;
    }

    char base[sizeof(resolution)]{};
    const DWORD length = GetEnvironmentVariableA("CNF_ULTRAWIDE_BASE_RESOLUTION", base, sizeof(base));
    const char* configured_base = length == 0 ? "default" : base;
    if (length < sizeof(base)) {
        constexpr struct {
            const char* base;
            DisplayMode mode;
        } modes[]{
            {"default", {3440, 1440}},
            {"3840x2160", {5120, 2160}},
            {"2560x1440", {3440, 1440}},
            {"1920x1080", {2560, 1080}},
            {"1664x936", {2240, 936}},
            {"1280x720", {1720, 720}},
        };
        for (const auto& entry : modes) {
            if (std::strcmp(configured_base, entry.base) != 0) continue;
            output = entry.mode;
            ultrawide_width = entry.mode.width;
            if (double_width) output.width = output.ui_width() * 2;
            std::snprintf(resolution, sizeof(resolution), "%ux%u", output.width, output.height);
            return true;
        }
    }
    std::fputs("cnf-ultrawide: unsupported base resolution\n", stderr);
    return false;
}

Byte* allocate_game_code(const MappedImage& image) {
    // The title's existing rel32 branches can reach code within 2 GiB of its image.
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const auto base = reinterpret_cast<std::uintptr_t>(image.base);
    const auto granularity = system.dwAllocationGranularity;
    const auto align = [granularity](std::uintptr_t address) {
        return (address + granularity - 1) & ~(static_cast<std::uintptr_t>(granularity) - 1);
    };
    auto address = align(base + image.header->OptionalHeader.SizeOfImage);
    const auto limit = std::min(base + 0x7fff0000, reinterpret_cast<std::uintptr_t>(system.lpMaximumApplicationAddress));
    while (address < limit) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region))) break;
        if (region.State == MEM_FREE && region.RegionSize >= system.dwPageSize) {
            if (const auto block = VirtualAlloc(reinterpret_cast<void*>(address), system.dwPageSize,
                    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) return static_cast<Byte*>(block);
        }
        address = align(reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize);
    }
    return nullptr;
}

std::vector<Byte> current_bytes(const MappedImage& image, std::uint32_t rva, std::size_t count) {
    return {image.base + rva, image.base + rva + count};
}

std::vector<Patch> game_patches(const MappedImage& image, Byte* code) {
    const auto settings_code = static_cast<std::uint32_t>(
        reinterpret_cast<std::uintptr_t>(code) - reinterpret_cast<std::uintptr_t>(image.base));
    const auto camera_code = settings_code + camera_stub_offset;
    const auto aspect_value = settings_code + aspect_stub_offset;
    const auto fov_value = settings_code + fov_stub_offset;
    const auto settings_copy = game_layout.settings_copy;
    // Keep the frontend on its 4K authored canvas and use the native output for the scene.
    // Settings copy and SDR mode based on gamingwithhomie/larp PR #182 (GPL-3.0-or-later).
    std::vector<Byte> copy_code{0xc5, 0xfc, 0x11, 0x86, 0x38, 0x06, 0x00, 0x00,
                                0xc6, 0x86, 0x38, 0x06, 0x00, 0x00, 0x01, 0x48, 0xb8};
    append(copy_code, (std::uint64_t{2160} << 32) | 3840);
    copy_code.insert(copy_code.end(), {0x48, 0x89, 0x86, 0x3c, 0x06, 0x00, 0x00, 0x48, 0xb8});
    append(copy_code, (std::uint64_t{output.height} << 32) | output.width);
    copy_code.insert(copy_code.end(), {0x48, 0x89, 0x86, 0x54, 0x06, 0x00, 0x00, 0xc5, 0xf8, 0x77, 0xe9});
    append(copy_code, displacement(settings_copy + 11, settings_code + static_cast<std::uint32_t>(copy_code.size()) + 4));
    std::memcpy(code, copy_code.data(), copy_code.size());
    std::vector<Byte> copy_jump{0xe9};
    append(copy_jump, displacement(settings_code, settings_copy + 5));
    copy_jump.resize(11, 0x90);

    std::vector<Byte> sdr_mode;
    append(sdr_mode, output.width);
    append(sdr_mode, output.height);
    append(sdr_mode, std::uint32_t{60});
    append(sdr_mode, std::uint32_t{1});

    // The camera uses a separate aspect table. Only redirect 3D camera calls, leaving the UI's 16:9 entry.
    std::vector<Byte> camera_stub{0xc5, 0xfa, 0x10, 0x05};
    append(camera_stub, displacement(aspect_value, camera_code + 8));
    camera_stub.push_back(0xc3);
    std::memcpy(code + camera_stub_offset, camera_stub.data(), camera_stub.size());
    const float aspect = static_cast<float>(output.width) / output.height;
    std::memcpy(code + aspect_stub_offset, &aspect, sizeof(aspect));
    // The camera scales its vertical FOV in degrees by this operand over the camera aspect. The
    // output aspect keeps the 16:9 vertical FOV; fov_scale narrows (below 1) or widens it. The
    // camera computes the FOV again each frame before this step, so the factor does not build up.
    const float fov_operand = aspect * settings.fov_scale;
    std::memcpy(code + fov_stub_offset, &fov_operand, sizeof(fov_operand));

    std::vector<Patch> patches{
        {settings_copy, {0xc5, 0xfc, 0x11, 0x86, 0x38, 0x06, 0x00, 0x00, 0xc5, 0xf8, 0x77}, copy_jump},
        {game_layout.sdr_mode, {0x00, 0x0f, 0x00, 0x00, 0x70, 0x08, 0x00, 0x00, 0x3c, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00}, sdr_mode},
        {game_layout.aspect_operand, current_bytes(image, game_layout.aspect_operand, 4),
            relative(fov_value, game_layout.aspect_operand + 4)},
    };
    for (const auto call : game_layout.camera_calls) {
        patches.push_back({call + 1, current_bytes(image, call + 1, 4), relative(camera_code, call + 5)});
    }
    for (const auto operand : game_layout.photo_capture_aspect) {
        if (operand) {
            patches.push_back({operand, current_bytes(image, operand, 4), relative(aspect_value, operand + 4)});
        }
    }
    if (game_layout.ui_safe_area_branch) {
        // Fit the UI once, in the host compositor. Keep the title's full UI rectangle.
        patches.push_back({game_layout.ui_safe_area_branch, {0x76, 0x2c}, {0xeb, 0x2c}});
    }
    return patches;
}

bool fit_ui_plane(D3D12_VIEWPORT& viewport, UINT target_width, UINT target_height, ID3D12Resource* const* plane) {
    if (target_width != output.width || target_height != output.height) return false;
    const auto source = (*plane)->GetDesc();
    if (source.Height == 0 || source.Width * 9 != static_cast<UINT64>(source.Height) * 16) return false;
    viewport.Width = static_cast<float>(output.ui_width());
    viewport.TopLeftX = (static_cast<float>(output.width) - viewport.Width) * 0.5f;
    static std::atomic_flag logged{};
    if (!logged.test_and_set(std::memory_order_relaxed)) {
        std::fprintf(stderr, "cnf-ultrawide: %llux%u UI plane fitted to %.0fx%.0f at x=%.0f\n",
            static_cast<unsigned long long>(source.Width), source.Height,
            viewport.Width, viewport.Height, viewport.TopLeftX);
    }
    return true;
}

bool fit_super_ultrawide_plane(D3D12_VIEWPORT& viewport, ID3D12Resource* const* plane, UINT blend) {
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    // The viewport shows the whole output: larp 4.5 fits it to the window, so it can be narrower than
    // the output (a 21:9 swap chain stretched over a 32:9 window). The UI keeps its share of it.
    const float ui_width = viewport.Width * static_cast<float>(output.ui_width()) / static_cast<float>(output.width);
    if (!blend || viewport.Width <= ui_width) return false;
    // The title presents the 16:9 UI as the blended plane. Its allocation can differ from its layout.
    const float target_width = viewport.Width;
    viewport.TopLeftX += (target_width - ui_width) * 0.5f;
    viewport.Width = ui_width;
    static std::atomic_flag logged{};
    if (!logged.test_and_set(std::memory_order_relaxed)) {
        const auto source = (*plane)->GetDesc();
        std::fprintf(stderr, "cnf-ultrawide: overlay %llux%u fitted to %.0fx%.0f at x=%.0f in %.0fx%.0f\n",
            static_cast<unsigned long long>(source.Width), source.Height,
            viewport.Width, viewport.Height, viewport.TopLeftX, target_width, viewport.Height);
    }
    return true;
}

void set_composite_viewport(ID3D12GraphicsCommandList* list, UINT target_width, UINT target_height,
                            ID3D12Resource* const* plane) {
    D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(target_width), static_cast<float>(target_height), 0.0f, 1.0f};
    fit_ui_plane(viewport, target_width, target_height, plane);
    list->RSSetViewports(1, &viewport);
}

void set_super_ultrawide_viewport(ID3D12GraphicsCommandList* list, D3D12_VIEWPORT* viewport,
                                 ID3D12Resource* const* plane, UINT blend) {
    fit_super_ultrawide_plane(*viewport, plane, blend);
    list->RSSetViewports(1, viewport);
}

// larp 4.5: CNF has computed the plane's viewport (fitted to the window); fit the 16:9 UI into it.
void set_v45_viewport(ID3D12GraphicsCommandList* list, D3D12_VIEWPORT* viewport,
                      ID3D12Resource* const* plane, UINT blend) {
    viewport->MinDepth = 0.0f;
    viewport->MaxDepth = 1.0f;
    // CNF presents the 16:9 UI as the blended plane, at 21:9 and at 32:9.
    fit_super_ultrawide_plane(*viewport, plane, blend);
    list->RSSetViewports(1, viewport);
}

LONG pixel(float position) {
    return static_cast<LONG>(std::lround(position));
}

void fill_seam(ID3D12GraphicsCommandList* list, const D3D12_VIEWPORT& plane, LONG left, LONG right,
               const D3D12_RECT& full, float screen_center) {
    // Fill the gap between two strips with the plane's outermost columns, stretched: screen fades,
    // dimming and panel backgrounds reach the edges, but HUD icons keep clear of them. An icon that
    // crosses a seam then skips the gap instead of being smeared across it.
    constexpr float band = 0.003f; // The part of the plane's width stretched over each piece.
    constexpr float margin = 256.0f;
    for (LONG x = left; x < right;) {
        const float start = static_cast<float>(x);
        const bool left_side = start < screen_center;
        const float column = left_side ? band : 1.0f - band;
        // The viewport must stay within D3D12's bounds of -32768 to 32767: a narrow band needs a wide
        // viewport, so the gap is filled in pieces.
        const float width = std::min(30000.0f, left_side ? (32767.0f - margin - start) / (1.0f - column) :
            (32768.0f - margin + start) / column);
        LONG end = std::min(right, x + std::max<LONG>(1, static_cast<LONG>(band * width)));
        if (left_side && screen_center < static_cast<float>(end)) end = std::max(x + 1, pixel(screen_center));
        const float middle = (start + static_cast<float>(end)) * 0.5f;
        D3D12_VIEWPORT stretched = plane;
        stretched.Width = width;
        stretched.TopLeftX = middle - column * width;
        if (stretched.TopLeftX >= -32768.0f && stretched.TopLeftX + width <= 32767.0f) {
            const D3D12_RECT area{x, full.top, end, full.bottom};
            list->RSSetViewports(1, &stretched);
            list->RSSetScissorRects(1, &area);
            list->DrawInstanced(3, 1, 0, 0);
        }
        x = end;
    }
}

// Decides on the GPU, each frame, whether the UI plane carries a fullscreen overlay: overlay.hlsl
// writes 1 into a 1x1 target when the plane's corners are covered, and the value is copied into a
// buffer that predicates the gap fills. The fills themselves use CNF's pipeline, as the strips do.
struct OverlayProbe {
    bool tried = false;
    bool ready = false;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pipeline = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE view{};
    ID3D12Resource* target = nullptr;
    ID3D12Resource* predicate = nullptr;
    D3D12_RESOURCE_STATES predicate_state = D3D12_RESOURCE_STATE_COPY_DEST;
    // The occupancy map: rendered each frame, copied into a ring of readback buffers and read on the
    // CPU when the GPU has had time to finish it, a few frames later.
    ID3D12PipelineState* occupancy = nullptr;
    ID3D12Resource* cells = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE cells_view{};
    std::array<ID3D12Resource*, 4> readback{};
    std::array<const std::uint32_t*, 4> mapped{};
    std::uint64_t frames = 0;
    std::uint64_t resume = 0; // The first map rendered since the strips came back after a menu.
};
OverlayProbe probe{};
constexpr UINT occupancy_columns = 256; // As in overlay.hlsl.
constexpr UINT occupancy_bands = 60;
constexpr UINT occupancy_pitch = occupancy_columns * sizeof(std::uint32_t);

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

bool create_probe(ID3D12GraphicsCommandList* list) {
    ID3D12Device* device = nullptr;
    if (FAILED(list->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device)))) return false;
    struct Release {
        ID3D12Device* device;
        ~Release() { device->Release(); }
    } release{device};

    using Serialize = HRESULT (WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const auto d3d12 = GetModuleHandleW(L"d3d12.dll");
    const auto serialize = d3d12 ? reinterpret_cast<Serialize>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    if (!serialize) return false;
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable = {1, &range};
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const D3D12_ROOT_SIGNATURE_DESC root_desc{1, &parameter, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT serialized = serialize(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    if (errors) errors->Release();
    if (FAILED(serialized)) return false;
    const HRESULT rooted = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
        __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&probe.root));
    blob->Release();
    if (FAILED(rooted)) return false;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = probe.root;
    pipeline.VS = {overlay_vs, sizeof(overlay_vs)};
    pipeline.PS = {overlay_ps, sizeof(overlay_ps)};
    pipeline.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pipeline.SampleMask = UINT_MAX;
    pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline.RasterizerState.DepthClipEnable = TRUE;
    pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline.NumRenderTargets = 1;
    pipeline.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
    pipeline.SampleDesc.Count = 1;
    if (FAILED(device->CreateGraphicsPipelineState(&pipeline, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(&probe.pipeline)))) return false;
    pipeline.PS = {occupancy_ps, sizeof(occupancy_ps)};
    if (FAILED(device->CreateGraphicsPipelineState(&pipeline, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(&probe.occupancy)))) return false;

    const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device->CreateDescriptorHeap(&heap, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&probe.heap)))) {
        return false;
    }
    probe.view = probe.heap->GetCPUDescriptorHandleForHeapStart();
    probe.cells_view = probe.view;
    probe.cells_view.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    const D3D12_HEAP_PROPERTIES local{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = 1;
    texture.Height = 1;
    texture.DepthOrArraySize = 1;
    texture.MipLevels = 1;
    texture.Format = DXGI_FORMAT_R32_UINT;
    texture.SampleDesc.Count = 1;
    texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
            nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&probe.target)))) return false;
    device->CreateRenderTargetView(probe.target, nullptr, probe.view);
    texture.Width = occupancy_columns;
    texture.Height = occupancy_bands;
    if (FAILED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
            nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&probe.cells)))) return false;
    device->CreateRenderTargetView(probe.cells, nullptr, probe.cells_view);

    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_HEAP_PROPERTIES readable{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC readback = buffer;
    readback.Width = occupancy_pitch * occupancy_bands;
    for (std::size_t i = 0; i < probe.readback.size(); ++i) {
        void* memory = nullptr;
        if (FAILED(device->CreateCommittedResource(&readable, D3D12_HEAP_FLAG_NONE, &readback, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&probe.readback[i]))) ||
            FAILED(probe.readback[i]->Map(0, nullptr, &memory))) return false;
        probe.mapped[i] = static_cast<const std::uint32_t*>(memory);
    }
    return SUCCEEDED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&probe.predicate)));
}
// larp 4.5's compositor binds 3 root constants after its root signature; setting the signature again
// clears them, so they are put back from CNF's frame with its pipeline.
void restore_root_constants(ID3D12GraphicsCommandList* list, const Byte* frame) {
    if (host_layout.frame_constants) list->SetGraphicsRoot32BitConstants(1, 3, frame + host_layout.frame_constants, 0);
}


// Runs the overlay probe (when overlay is set) and the occupancy map. Returns whether the overlay
// predicate was written this frame.
bool probe_overlay(ID3D12GraphicsCommandList* list, Byte* frame, D3D12_GPU_DESCRIPTOR_HANDLE table, bool overlay) {
    if (!host_layout.root_signature) return false;
    if (!probe.tried) {
        probe.tried = true;
        probe.ready = create_probe(list);
        std::fputs(probe.ready ? "cnf-ultrawide: HUD gap fill follows fullscreen overlays\n" :
            "cnf-ultrawide: the overlay probe could not be created; gaps are filled only in photo mode\n", stderr);
    }
    if (!probe.ready) return false;
    list->SetGraphicsRootSignature(probe.root);
    list->SetGraphicsRootDescriptorTable(0, table);

    // The occupancy map, into the next readback buffer of the ring.
    list->OMSetRenderTargets(1, &probe.cells_view, FALSE, nullptr);
    list->SetPipelineState(probe.occupancy);
    const D3D12_VIEWPORT map{0.0f, 0.0f, static_cast<float>(occupancy_columns), static_cast<float>(occupancy_bands), 0.0f, 1.0f};
    const D3D12_RECT map_area{0, 0, static_cast<LONG>(occupancy_columns), static_cast<LONG>(occupancy_bands)};
    list->RSSetViewports(1, &map);
    list->RSSetScissorRects(1, &map_area);
    list->DrawInstanced(3, 1, 0, 0);
    D3D12_RESOURCE_BARRIER barriers[2]{
        transition(probe.cells, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
    };
    list->ResourceBarrier(1, barriers);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = probe.readback[probe.frames % probe.readback.size()];
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_UINT, occupancy_columns, occupancy_bands, 1, occupancy_pitch};
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = probe.cells;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    barriers[0] = transition(probe.cells, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list->ResourceBarrier(1, barriers);
    ++probe.frames;

    if (overlay) {
        list->OMSetRenderTargets(1, &probe.view, FALSE, nullptr);
        list->SetPipelineState(probe.pipeline);
        const D3D12_VIEWPORT one{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
        const D3D12_RECT pixel_area{0, 0, 1, 1};
        list->RSSetViewports(1, &one);
        list->RSSetScissorRects(1, &pixel_area);
        list->DrawInstanced(3, 1, 0, 0);
        barriers[0] = transition(probe.target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barriers[1] = transition(probe.predicate, probe.predicate_state, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(probe.predicate_state == D3D12_RESOURCE_STATE_COPY_DEST ? 1 : 2, barriers);
        destination.pResource = probe.predicate;
        destination.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_UINT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
        source.pResource = probe.target;
        list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        barriers[0] = transition(probe.target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        barriers[1] = transition(probe.predicate, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PREDICATION);
        list->ResourceBarrier(2, barriers);
        probe.predicate_state = D3D12_RESOURCE_STATE_PREDICATION;
    }

    // Put back CNF's target, root signature, pipeline and the plane's descriptor table.
    list->OMSetRenderTargets(1, reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE*>(frame + host_layout.frame_rtv), FALSE, nullptr);
    list->SetGraphicsRootSignature(*reinterpret_cast<ID3D12RootSignature* const*>(host + host_layout.root_signature));
    list->SetPipelineState(*reinterpret_cast<ID3D12PipelineState* const*>(frame + host_layout.frame_pipeline));
    restore_root_constants(list, frame);
    list->SetGraphicsRootDescriptorTable(0, table);
    return overlay;
}

// The oldest occupancy map of the ring, which the GPU has finished, or null in the first frames.
const std::uint32_t* finished_occupancy() {
    if (!probe.ready || probe.frames < probe.resume + probe.readback.size()) return nullptr;
    return probe.mapped[probe.frames % probe.readback.size()];
}

struct BandSeams {
    std::array<float, occupancy_bands> left, right; // The plane columns where the strips meet, 0 to 1.
};

void place_seam(const std::uint32_t* cells, float nominal, float lowest, float highest, std::array<float, occupancy_bands>& seams) {
    // Bands where something crosses the nominal boundary, and their neighbors that do too, form one
    // group: its boundary moves to the clear column nearest the nominal one, so an element stays whole.
    const auto column = static_cast<UINT>(std::clamp(nominal * occupancy_columns, 0.0f, occupancy_columns - 1.0f));
    const auto first = static_cast<UINT>(std::ceil(lowest * occupancy_columns));
    const auto last = static_cast<UINT>(std::floor(highest * occupancy_columns));
    const auto filled = [cells](UINT band, UINT x) { return cells[band * occupancy_columns + x] != 0; };
    for (UINT band = 0; band < occupancy_bands;) {
        seams[band] = nominal;
        if (!filled(band, column)) {
            ++band;
            continue;
        }
        // Up to two clear bands between filled ones still join the group: lines of a text without a
        // background have clear rows between them.
        UINT end = band;
        while (end < occupancy_bands) {
            if (filled(end, column)) ++end;
            else if (end + 1 < occupancy_bands && filled(end + 1, column)) end += 2;
            else if (end + 2 < occupancy_bands && filled(end + 2, column)) end += 3;
            else break;
        }
        float best = nominal;
        float distance = 2.0f;
        for (UINT x = first; x <= last && x < occupancy_columns; ++x) {
            bool clear = true;
            for (UINT b = band; b < end && clear; ++b) clear = !filled(b, x);
            const float position = (x + 0.5f) / occupancy_columns;
            if (clear && std::fabs(position - nominal) < distance) {
                best = position;
                distance = std::fabs(position - nominal);
            }
        }
        for (UINT b = band; b < end; ++b) seams[b] = best;
        band = end;
    }
}

// The spread HUD built on the GPU in the frame it is shown (remap.hlsl): the occupancy map, the
// boundaries chosen from it, and the plane rearranged into a wider image that CNF then draws with
// its own pipeline. The descriptors come from CNF's own ring, so no descriptor heap changes.
struct GpuLayout {
    bool tried = false;
    bool ready = false;
    ID3D12Device* device = nullptr;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* occupancy = nullptr;
    ID3D12PipelineState* choose = nullptr;
    ID3D12PipelineState* remap = nullptr;
    DXGI_FORMAT remap_format = DXGI_FORMAT_UNKNOWN;
    ID3D12DescriptorHeap* targets = nullptr; // Render target views: the map, the boundaries, the image.
    UINT target_size = 0;
    ID3D12Resource* cells = nullptr;
    ID3D12Resource* seams = nullptr;
    ID3D12Resource* image = nullptr;
    UINT image_width = 0;
    UINT image_height = 0;
    DXGI_FORMAT image_format = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES image_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    // Copies of the map and the boundaries, read a few frames later to check the GPU against place_seam.
    std::array<ID3D12Resource*, 4> readback{};
    std::array<const Byte*, 4> mapped{};
    std::uint64_t frames = 0;
    std::uint64_t resume = 0;
    std::uint64_t checks = 0;
    bool mismatch_logged = false;
};
GpuLayout gpu{};
constexpr UINT seams_offset = occupancy_pitch * occupancy_bands; // Of the boundaries in a readback buffer.

struct LayoutConstants {
    float nominal_left, nominal_right, lowest_left, highest_left, lowest_right, highest_right, shift;
    std::uint32_t mode;
};

D3D12_CPU_DESCRIPTOR_HANDLE target_view(UINT index) {
    auto handle = gpu.targets->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(index) * gpu.target_size;
    return handle;
}

ID3D12Resource* create_texture(DXGI_FORMAT format, UINT width, UINT height, UINT view) {
    const D3D12_HEAP_PROPERTIES local{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = width;
    texture.Height = height;
    texture.DepthOrArraySize = 1;
    texture.MipLevels = 1;
    texture.Format = format;
    texture.SampleDesc.Count = 1;
    texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource* resource = nullptr;
    if (FAILED(gpu.device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
            nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&resource)))) return nullptr;
    gpu.device->CreateRenderTargetView(resource, nullptr, target_view(view));
    return resource;
}

ID3D12PipelineState* create_pass(const void* shader, std::size_t size, DXGI_FORMAT format) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = gpu.root;
    pipeline.VS = {overlay_vs, sizeof(overlay_vs)};
    pipeline.PS = {shader, size};
    pipeline.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pipeline.SampleMask = UINT_MAX;
    pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline.RasterizerState.DepthClipEnable = TRUE;
    pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline.NumRenderTargets = 1;
    pipeline.RTVFormats[0] = format;
    pipeline.SampleDesc.Count = 1;
    ID3D12PipelineState* state = nullptr;
    return SUCCEEDED(gpu.device->CreateGraphicsPipelineState(&pipeline, __uuidof(ID3D12PipelineState),
        reinterpret_cast<void**>(&state))) ? state : nullptr;
}

bool create_gpu_layout(ID3D12GraphicsCommandList* list) {
    if (FAILED(list->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&gpu.device)))) return false;
    using Serialize = HRESULT (WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const auto d3d12 = GetModuleHandleW(L"d3d12.dll");
    const auto serialize = d3d12 ? reinterpret_cast<Serialize>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    if (!serialize) return false;
    D3D12_DESCRIPTOR_RANGE ranges[3]{};
    D3D12_ROOT_PARAMETER parameters[4]{};
    for (UINT i = 0; i < 3; ++i) {
        ranges[i] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, i, 0, 0};
        parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[i].DescriptorTable = {1, &ranges[i]};
        parameters[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[3].Constants = {0, 0, sizeof(LayoutConstants) / 4};
    parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const D3D12_ROOT_SIGNATURE_DESC root_desc{4, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT serialized = serialize(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    if (errors) errors->Release();
    if (FAILED(serialized)) return false;
    const HRESULT rooted = gpu.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
        __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&gpu.root));
    blob->Release();
    if (FAILED(rooted)) return false;
    gpu.occupancy = create_pass(occupancy_ps, sizeof(occupancy_ps), DXGI_FORMAT_R32_UINT);
    gpu.choose = create_pass(choose_ps, sizeof(choose_ps), DXGI_FORMAT_R32_FLOAT);
    if (!gpu.occupancy || !gpu.choose) return false;

    const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(gpu.device->CreateDescriptorHeap(&heap, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&gpu.targets)))) {
        return false;
    }
    gpu.target_size = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    gpu.cells = create_texture(DXGI_FORMAT_R32_UINT, occupancy_columns, occupancy_bands, 0);
    gpu.seams = create_texture(DXGI_FORMAT_R32_FLOAT, occupancy_bands, 2, 1);
    if (!gpu.cells || !gpu.seams) return false;

    const D3D12_HEAP_PROPERTIES readable{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = seams_offset + 2 * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (std::size_t i = 0; i < gpu.readback.size(); ++i) {
        void* memory = nullptr;
        if (FAILED(gpu.device->CreateCommittedResource(&readable, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&gpu.readback[i]))) ||
            FAILED(gpu.readback[i]->Map(0, nullptr, &memory))) return false;
        gpu.mapped[i] = static_cast<const Byte*>(memory);
    }
    return true;
}

bool prepare_image(DXGI_FORMAT format, UINT width, UINT height) {
    // A resource or pipeline the GPU may still use is kept rather than released; this only happens
    // when the plane's size or format changes.
    if (format != gpu.remap_format) {
        const auto remap = create_pass(remap_ps, sizeof(remap_ps), format);
        if (!remap) return false;
        gpu.remap = remap;
        gpu.remap_format = format;
    }
    if (gpu.image && gpu.image_format == format && gpu.image_width == width && gpu.image_height == height) return true;
    const auto image = create_texture(format, width, height, 2);
    if (!image) return false;
    gpu.image = image;
    gpu.image_format = format;
    gpu.image_width = width;
    gpu.image_height = height;
    gpu.image_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    std::fprintf(stderr, "cnf-ultrawide: GPU HUD image %ux%u, format %d\n", width, height, static_cast<int>(format));
    return true;
}

struct RingSlot {
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu;
};

// The slot CNF took last: its plane's descriptor table (larp 4.5 keeps it in no register at the draw).
D3D12_GPU_DESCRIPTOR_HANDLE last_ring_table() {
    const auto counter = reinterpret_cast<volatile LONG*>(host + host_layout.ring_counter);
    const auto index = static_cast<UINT>(*counter - 1) & 63u;
    const auto offset = index * *reinterpret_cast<const UINT*>(host + host_layout.ring_increment);
    return {*reinterpret_cast<const UINT64*>(host + host_layout.ring_gpu) + offset};
}

RingSlot ring_slot() {
    // As CNF takes a slot for a plane: the counter's next value modulo 64, times the descriptor size.
    const auto counter = reinterpret_cast<volatile LONG*>(host + host_layout.ring_counter);
    const auto index = static_cast<UINT>(InterlockedExchangeAdd(counter, 1)) & 63u;
    const auto offset = index * *reinterpret_cast<const UINT*>(host + host_layout.ring_increment);
    return {{*reinterpret_cast<const SIZE_T*>(host + host_layout.ring_cpu) + offset},
            {*reinterpret_cast<const UINT64*>(host + host_layout.ring_gpu) + offset}};
}

void check_gpu_seams(float edge) {
    // The copies four frames back are finished. Compare the GPU's boundaries with place_seam's.
    if (gpu.frames < gpu.resume + gpu.readback.size() || gpu.frames % 15 != 0) return;
    const Byte* copy = gpu.mapped[gpu.frames % gpu.readback.size()];
    const auto cells = reinterpret_cast<const std::uint32_t*>(copy);
    BandSeams expected{};
    place_seam(cells, edge, 0.04f, 0.48f, expected.left);
    place_seam(cells, 1.0f - edge, 0.52f, 0.96f, expected.right);
    const auto left = reinterpret_cast<const float*>(copy + seams_offset);
    const auto right = reinterpret_cast<const float*>(copy + seams_offset + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    ++gpu.checks;
    for (UINT band = 0; band < occupancy_bands; ++band) {
        if (std::fabs(left[band] - expected.left[band]) > 1e-4f || std::fabs(right[band] - expected.right[band]) > 1e-4f) {
            if (!gpu.mismatch_logged) {
                gpu.mismatch_logged = true;
                std::fprintf(stderr, "cnf-ultrawide: GPU seams differ from place_seam at band %u: %.4f/%.4f, expected %.4f/%.4f\n",
                    band, left[band], right[band], expected.left[band], expected.right[band]);
            }
            return;
        }
    }
    if (gpu.checks % 120 == 1) {
        std::fprintf(stderr, "cnf-ultrawide: GPU seams match place_seam (%llu checks)\n", static_cast<unsigned long long>(gpu.checks));
    }
}

void transition_all(ID3D12GraphicsCommandList* list, std::initializer_list<D3D12_RESOURCE_BARRIER> barriers) {
    list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.begin());
}

bool draw_gpu_layout(ID3D12GraphicsCommandList* list, Byte* frame, D3D12_GPU_DESCRIPTOR_HANDLE table,
                     const D3D12_VIEWPORT& viewport, const D3D12_RECT& full, float center, float hud_px,
                     float edge, bool fixed) {
    if (!host_layout.ring_counter || !host_layout.root_signature) return false;
    if (!gpu.tried) {
        gpu.tried = true;
        gpu.ready = create_gpu_layout(list);
        std::fputs(gpu.ready ? "cnf-ultrawide: HUD boundaries are placed on the GPU in the frame they are shown\n" :
            "cnf-ultrawide: the GPU HUD layout could not be created; boundaries are placed a few frames late\n", stderr);
    }
    if (!gpu.ready) return false;
    const auto plane = (**reinterpret_cast<ID3D12Resource* const* const*>(frame + host_layout.frame_plane))->GetDesc();
    const auto format = *reinterpret_cast<const DXGI_FORMAT*>(frame + host_layout.frame_format);
    const auto width = static_cast<UINT>(plane.Width);
    const auto image_width = static_cast<UINT>(std::lround(plane.Width * (hud_px / viewport.Width)));
    if (image_width <= width || !prepare_image(format, image_width, plane.Height)) {
        static std::atomic_flag logged{};
        if (!logged.test_and_set()) std::fprintf(stderr, "cnf-ultrawide: GPU HUD image unavailable for format %d\n", static_cast<int>(format));
        return false;
    }

    const auto cells_slot = ring_slot();
    const auto seams_slot = ring_slot();
    const auto image_slot = ring_slot();
    gpu.device->CreateShaderResourceView(gpu.cells, nullptr, cells_slot.cpu);
    gpu.device->CreateShaderResourceView(gpu.seams, nullptr, seams_slot.cpu);
    gpu.device->CreateShaderResourceView(gpu.image, nullptr, image_slot.cpu);
    const std::uint32_t fill = settings.gap_fill == Settings::GapFill::always ? 1u :
        settings.gap_fill == Settings::GapFill::never ? 2u : 0u;
    const LayoutConstants constants{edge, 1.0f - edge, 0.04f, 0.48f, 0.52f, 0.96f,
        (image_width - width) * 0.5f, (fixed ? 1u : 0u) | (fill << 1)};

    list->SetGraphicsRootSignature(gpu.root);
    list->SetGraphicsRootDescriptorTable(0, table);
    list->SetGraphicsRoot32BitConstants(3, sizeof(constants) / 4, &constants, 0);
    if (gpu.image_state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        transition_all(list, {transition(gpu.image, gpu.image_state, D3D12_RESOURCE_STATE_RENDER_TARGET)});
    }
    const auto pass = [list](ID3D12PipelineState* state, UINT target, UINT pass_width, UINT pass_height) {
        const auto view = target_view(target);
        const D3D12_VIEWPORT area{0.0f, 0.0f, static_cast<float>(pass_width), static_cast<float>(pass_height), 0.0f, 1.0f};
        const D3D12_RECT rect{0, 0, static_cast<LONG>(pass_width), static_cast<LONG>(pass_height)};
        list->OMSetRenderTargets(1, &view, FALSE, nullptr);
        list->SetPipelineState(state);
        list->RSSetViewports(1, &area);
        list->RSSetScissorRects(1, &rect);
        list->DrawInstanced(3, 1, 0, 0);
    };
    constexpr auto read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE;
    pass(gpu.occupancy, 0, occupancy_columns, occupancy_bands);
    transition_all(list, {transition(gpu.cells, D3D12_RESOURCE_STATE_RENDER_TARGET, read)});
    list->SetGraphicsRootDescriptorTable(1, cells_slot.gpu);
    pass(gpu.choose, 1, occupancy_bands, 2);
    transition_all(list, {transition(gpu.seams, D3D12_RESOURCE_STATE_RENDER_TARGET, read)});

    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = gpu.readback[gpu.frames % gpu.readback.size()];
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_UINT, occupancy_columns, occupancy_bands, 1, occupancy_pitch};
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = gpu.cells;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    destination.PlacedFootprint = {seams_offset, {DXGI_FORMAT_R32_FLOAT, occupancy_bands, 2, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
    source.pResource = gpu.seams;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);

    list->SetGraphicsRootDescriptorTable(2, seams_slot.gpu);
    pass(gpu.remap, 2, image_width, plane.Height);
    transition_all(list, {
        transition(gpu.image, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        transition(gpu.cells, read, D3D12_RESOURCE_STATE_RENDER_TARGET),
        transition(gpu.seams, read, D3D12_RESOURCE_STATE_RENDER_TARGET),
    });
    gpu.image_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    ++gpu.frames;

    // CNF's draw of the wider image over the HUD's width, with its target, root signature and pipeline.
    list->OMSetRenderTargets(1, reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE*>(frame + host_layout.frame_rtv), FALSE, nullptr);
    list->SetGraphicsRootSignature(*reinterpret_cast<ID3D12RootSignature* const*>(host + host_layout.root_signature));
    list->SetPipelineState(*reinterpret_cast<ID3D12PipelineState* const*>(frame + host_layout.frame_pipeline));
    restore_root_constants(list, frame);
    list->SetGraphicsRootDescriptorTable(0, image_slot.gpu);
    D3D12_VIEWPORT wide = viewport;
    wide.TopLeftX = center - hud_px * 0.5f;
    wide.Width = hud_px;
    list->RSSetViewports(1, &wide);
    list->RSSetScissorRects(1, &full);
    list->DrawInstanced(3, 1, 0, 0);
    if (!fixed) check_gpu_seams(edge);
    return true;
}

// Diagnostics: each kind of plane CNF composites (size, blend, target) once, with what the mod did to it.
void log_plane(ID3D12Resource* const* plane, UINT blend, std::uint64_t target, const D3D12_VIEWPORT& given,
               const D3D12_VIEWPORT& fitted, bool ui) {
    static std::uint64_t seen[32]{};
    static std::atomic<int> count{0};
    const auto desc = (*plane)->GetDesc();
    const std::uint64_t key = (desc.Width << 40) ^ (std::uint64_t{desc.Height} << 24) ^ (std::uint64_t{blend} << 20) ^
        (target & 0xfffff) ^ (static_cast<std::uint64_t>(given.Width) << 4);
    const int n = count.load(std::memory_order_relaxed);
    for (int i = 0; i < n && i < 32; ++i) if (seen[i] == key) return;
    if (n >= 32) return;
    seen[n] = key;
    count.store(n + 1, std::memory_order_relaxed);
    std::fprintf(stderr, "cnf-ultrawide: plane %llux%u blend %u target %ux%u viewport %.0fx%.0f at %.0f -> %.0fx%.0f at %.0f (%s)\n",
        static_cast<unsigned long long>(desc.Width), desc.Height, blend, static_cast<UINT>(target),
        static_cast<UINT>(target >> 32), given.Width, given.Height, given.TopLeftX, fitted.Width, fitted.Height,
        fitted.TopLeftX, ui ? "UI fitted" : "kept");
}

void composite_plane(ID3D12GraphicsCommandList* list, Byte* frame, std::uint64_t target, UINT target_height,
                     D3D12_GPU_DESCRIPTOR_HANDLE table) {
    // Called in place of CNF's viewport, scissor, topology and draw for one plane. frame is CNF's RBP.
    const auto target_width = static_cast<UINT>(target);
    const D3D12_RECT full{0, 0, static_cast<LONG>(target_width), static_cast<LONG>(target >> 32)};
    const auto plane = *reinterpret_cast<ID3D12Resource* const* const*>(frame + host_layout.frame_plane);
    D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(target_width), static_cast<float>(target_height), 0.0f, 1.0f};
    bool ui;
    D3D12_VIEWPORT given{};
    if (host_layout.composite_v45) {
        // larp 4.5: CNF's viewport fitted to the window; the plane's table is the ring slot it took last.
        table = last_ring_table();
        std::memcpy(&viewport, frame + host_layout.frame_viewport, sizeof(viewport));
        given = viewport;
        ui = fit_super_ultrawide_plane(viewport, plane, frame[host_layout.frame_blend]);
        log_plane(plane, frame[host_layout.frame_blend], target, given, viewport, ui);
    } else if (output.super_ultrawide() && host_layout.composite_arguments_verified) {
        // Use CNF's initialized target viewport and the same blend flag as its pipeline.
        std::memcpy(&viewport, frame + host_layout.frame_viewport, sizeof(viewport));
        ui = fit_super_ultrawide_plane(viewport, plane, frame[host_layout.frame_blend]);
    } else {
        ui = fit_ui_plane(viewport, target_width, target_height, plane);
    }
    std::memcpy(frame + host_layout.frame_viewport, &full, sizeof(full)); // CNF leaves its scissor rectangle here.
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &full);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const float edge = ui ? hud_spread() : 0.0f;
    static bool was_spread = false; // The maps made before a menu opened do not describe the HUD after it.
    if (ui) {
        if (edge > 0.0f && !was_spread) {
            probe.resume = probe.frames;
            gpu.resume = gpu.frames;
        }
        was_spread = edge > 0.0f;
    }
    if (edge <= 0.0f) {
        list->DrawInstanced(3, 1, 0, 0);
        return;
    }

    // The fitted viewport is centered in the target: recover the target's extent around it.
    const float center = viewport.TopLeftX + viewport.Width * 0.5f;
    // larp 4.5: the output shows in CNF's viewport, which can be narrower than the target.
    const float full_width = host_layout.composite_v45 ? given.Width :
        std::min(center, static_cast<float>(target_width) - center) * 2.0f;
    const float spread = host_layout.composite_v45 ?
        static_cast<float>(hud_width) * given.Width / static_cast<float>(output.width) :
        static_cast<float>(hud_width) * viewport.Height / static_cast<float>(output.height);
    const auto strips = hud_strips(center - full_width * 0.5f, full_width, viewport.Width, spread, edge);
    const bool photo = hud_layout.load(std::memory_order_relaxed) == HudLayout::photo;
    if (settings.seams == Settings::Seams::gpu &&
        draw_gpu_layout(list, frame, table, viewport, full, center, std::min(spread, full_width), edge, photo)) {
        static std::atomic_flag logged{};
        if (!logged.test_and_set(std::memory_order_relaxed)) {
            std::fprintf(stderr, "cnf-ultrawide: HUD spread to %.0f px on the GPU\n", std::min(spread, full_width));
        }
        return;
    }
    // Gaps are filled only while a fullscreen overlay covers the plane, so HUD icons skip them.
    const bool moving_seams = !photo && settings.seams != Settings::Seams::fixed;
    bool fill = settings.gap_fill == Settings::GapFill::always;
    bool predicated = false;
    if (settings.gap_fill == Settings::GapFill::automatic || moving_seams) {
        predicated = probe_overlay(list, frame, table, settings.gap_fill == Settings::GapFill::automatic);
        if (settings.gap_fill == Settings::GapFill::automatic) fill = predicated || photo;
    }

    // Where the strips meet in each band of rows: in a clear column near the nominal boundary.
    BandSeams seams{};
    seams.left.fill(edge);
    seams.right.fill(1.0f - edge);
    if (const auto cells = moving_seams ? finished_occupancy() : nullptr) {
        place_seam(cells, edge, 0.04f, 0.48f, seams.left);
        place_seam(cells, 1.0f - edge, 0.52f, 0.96f, seams.right);
    }
    const auto row = [&](UINT band) {
        if (band == 0) return full.top;
        if (band >= occupancy_bands) return full.bottom;
        return pixel(viewport.TopLeftY + viewport.Height * band / occupancy_bands);
    };
    const float plane_width = viewport.Width;
    struct Run {
        LONG top, bottom;
        float left, right;
    };
    std::array<Run, occupancy_bands> runs{};
    std::size_t run_count = 0;
    for (UINT band = 0; band < occupancy_bands;) {
        UINT end = band + 1;
        while (end < occupancy_bands && seams.left[end] == seams.left[band] && seams.right[end] == seams.right[band]) ++end;
        runs[run_count++] = {row(band), row(end), seams.left[band], seams.right[band]};
        band = end;
    }
    for (std::size_t r = 0; r < run_count; ++r) {
        const auto& run = runs[r];
        const std::array<float, 3> from{0.0f, run.left, run.right};
        const std::array<float, 3> to{run.left, run.right, 1.0f};
        for (std::size_t i = 0; i < strips.origin.size(); ++i) {
            const D3D12_RECT area{pixel(strips.origin[i] + from[i] * plane_width), run.top, pixel(strips.origin[i] + to[i] * plane_width), run.bottom};
            if (area.right <= area.left || area.bottom <= area.top) continue;
            D3D12_VIEWPORT strip = viewport;
            strip.TopLeftX = strips.origin[i];
            list->RSSetViewports(1, &strip);
            list->RSSetScissorRects(1, &area);
            list->DrawInstanced(3, 1, 0, 0);
        }
    }
    if (fill) {
        if (predicated) list->SetPredication(probe.predicate, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
        for (std::size_t r = 0; r < run_count; ++r) {
            const auto& run = runs[r];
            const D3D12_RECT rows{full.left, run.top, full.right, run.bottom};
            if (run.left < run.right) {
                fill_seam(list, viewport, pixel(strips.origin[0] + run.left * plane_width), pixel(strips.origin[1] + run.left * plane_width), rows, center);
                fill_seam(list, viewport, pixel(strips.origin[1] + run.right * plane_width), pixel(strips.origin[2] + run.right * plane_width), rows, center);
            } else {
                fill_seam(list, viewport, pixel(strips.origin[0] + run.left * plane_width), pixel(strips.origin[2] + run.right * plane_width), rows, center);
            }
        }
        if (predicated) list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    }
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &full);
    static std::atomic_flag logged{};
    if (!logged.test_and_set(std::memory_order_relaxed)) {
        std::fprintf(stderr, "cnf-ultrawide: HUD spread to %.0f px: strips at x=%.0f/%.0f/%.0f, seams %ld-%ld and %ld-%ld\n",
            std::min(spread, full_width), strips.origin[0], strips.origin[1], strips.origin[2],
            pixel(strips.right[0]), pixel(strips.left[1]), pixel(strips.right[1]), pixel(strips.left[2]));
    }
}

Patch composite_viewport_patch(const MappedImage& image) {
    if (host_layout.composite_v45 && host_layout.composite_draw_verified) {
        // larp 4.5: the viewport through the draw (130 bytes). The target's packed size is in r15, its
        // height in esi; composite_plane finds the plane's descriptor table in CNF's ring.
        auto before = current_bytes(image, host_layout.composite, composite_draw_size);
        std::vector<Byte> after{
            0x48, 0x89, 0xf9,                                      // mov rcx, rdi
            0x48, 0x89, 0xea,                                      // mov rdx, rbp
            0x4d, 0x89, 0xf8,                                      // mov r8, r15
            0x41, 0x89, 0xf1,                                      // mov r9d, esi
            0x48, 0xc7, 0x44, 0x24, 0x20, 0x00, 0x00, 0x00, 0x00,  // mov qword [rsp+0x20], 0 (table: from the ring)
            0x48, 0xb8,                                            // mov rax, composite_plane
        };
        append(after, reinterpret_cast<std::uintptr_t>(composite_plane));
        after.insert(after.end(), {0xff, 0xd0});                // call rax
        after.resize(before.size(), 0x90);
        return {host_layout.composite, std::move(before), std::move(after)};
    }
    if (host_layout.composite_v45) {
        // larp 4.5: replace the depth range and the RSSetViewports call (40 bytes); the viewport CNF
        // computed is already in its frame. set_v45_viewport sets the depth range itself.
        auto before = current_bytes(image, host_layout.composite, composite_viewport_size);
        std::vector<Byte> after{0x48, 0x89, 0xf9, 0x48, 0x8d, 0x95};          // mov rcx, rdi; lea rdx, [rbp+viewport]
        append(after, host_layout.frame_viewport);
        after.insert(after.end(), {0x4c, 0x8b, 0x85});                       // mov r8, [rbp+plane]
        append(after, host_layout.frame_plane);
        after.insert(after.end(), {0x44, 0x0f, 0xb6, 0x8d});                 // movzx r9d, byte ptr [rbp+blend]
        append(after, host_layout.frame_blend);
        after.insert(after.end(), {0x48, 0xb8});                             // mov rax, set_v45_viewport
        append(after, reinterpret_cast<std::uintptr_t>(set_v45_viewport));
        after.insert(after.end(), {0xff, 0xd0});                             // call rax
        after.resize(before.size(), 0x90);
        return {host_layout.composite, std::move(before), std::move(after)};
    }
    if (host_layout.composite_draw_verified) {
        auto before = current_bytes(image, host_layout.composite, composite_draw_size);
        std::vector<Byte> after{
            0x48, 0x89, 0xf9,                                      // mov rcx, rdi
            0x48, 0x89, 0xea,                                      // mov rdx, rbp
            0x4d, 0x89, 0xf0,                                      // mov r8, r14
            0x41, 0x89, 0xf1,                                      // mov r9d, esi
            0x4c, 0x89, 0x7c, 0x24, 0x20,                          // mov [rsp+0x20], r15 (the plane's descriptor table)
            0x48, 0xb8,                                            // mov rax, composite_plane
        };
        append(after, reinterpret_cast<std::uintptr_t>(composite_plane));
        after.insert(after.end(), {0xff, 0xd0});                // call rax
        after.resize(before.size(), 0x90);
        return {host_layout.composite, std::move(before), std::move(after)};
    }
    auto before = current_bytes(image, host_layout.composite, composite_viewport_size);
    std::vector<Byte> after;
    if (output.super_ultrawide() && host_layout.composite_arguments_verified) {
        // Use CNF's initialized target viewport and the same blend flag as its pipeline.
        after = {
            0x48, 0x89, 0xf9,                                      // mov rcx, rdi
            0x48, 0x8d, 0x95, 0x98, 0x02, 0x00, 0x00,             // lea rdx, [rbp+0x298]
            0x4c, 0x8b, 0x85, 0x48, 0x03, 0x00, 0x00,             // mov r8, [rbp+0x348]
            0x44, 0x0f, 0xb6, 0x8d, 0xcf, 0x02, 0x00, 0x00,       // movzx r9d, byte ptr [rbp+0x2cf]
            0x48, 0xb8,                                            // mov rax, set_super_ultrawide_viewport
        };
        append(after, reinterpret_cast<std::uintptr_t>(set_super_ultrawide_viewport));
    } else {
        after = {
            0x48, 0x89, 0xf9,                                      // mov rcx, rdi
            0x44, 0x89, 0xf2,                                      // mov edx, r14d
            0x41, 0x89, 0xf0,                                      // mov r8d, esi
            0x4c, 0x8b, 0x8d, 0x48, 0x03, 0x00, 0x00,             // mov r9, [rbp+0x348]
            0x48, 0xb8,                                            // mov rax, set_composite_viewport
        };
        append(after, reinterpret_cast<std::uintptr_t>(set_composite_viewport));
    }
    after.insert(after.end(), {0xff, 0xd0});                    // call rax
    after.resize(before.size(), 0x90);
    return {host_layout.composite, std::move(before), std::move(after)};
}

float menu_mouse_x(float x) {
    // Invert the horizontal transform of the centered compositor viewport.
    return (x - 0.5f) * (static_cast<float>(output.width) / output.ui_width()) + 0.5f;
}

float hud_mouse_x(float x, float edge) {
    // Invert the strips of the spread HUD. A point in a seam goes to the nearer strip's edge.
    const float ui = static_cast<float>(output.ui_width());
    const auto strips = hud_strips(0.0f, static_cast<float>(output.width), ui, static_cast<float>(hud_width), edge);
    const float position = x * output.width;
    if (position < (strips.right[0] + strips.left[1]) * 0.5f) {
        return std::min((position - strips.origin[0]) / ui, edge);
    }
    if (position < (strips.right[1] + strips.left[2]) * 0.5f) {
        return std::clamp((position - strips.origin[1]) / ui, edge, 1.0f - edge);
    }
    return std::max((position - strips.origin[2]) / ui, 1.0f - edge);
}

std::uint64_t normalize_menu_mouse_position(std::uint32_t packed, int client_width, int client_height, UINT message) {
    const auto mouse_x = static_cast<std::int16_t>(packed);
    const auto mouse_y = static_cast<std::int16_t>(packed >> 16);
    // Keep menu mouse input working for devices that only provide ordinary window messages.
    if (message == WM_MOUSEMOVE) {
        thread_local std::uint32_t previous = packed;
        if (packed != previous) last_device.store(InputDevice::mouse, std::memory_order_relaxed);
        previous = packed;
    } else if (message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN || message == WM_MBUTTONDOWN ||
               message == WM_XBUTTONDOWN || message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) {
        last_device.store(InputDevice::mouse, std::memory_order_relaxed);
    }
    float x = static_cast<float>(mouse_x) / client_width;
    const float y = static_cast<float>(mouse_y) / client_height;
    // Fullscreen menus are centered at 16:9; photo mode uses the HUD layout.
    if (fullscreen_menu()) {
        const float edge = hud_spread();
        x = edge > 0.0f ? hud_mouse_x(x, edge) : menu_mouse_x(x);
    }
    const float coordinates[]{y, x};
    std::uint64_t result;
    std::memcpy(&result, coordinates, sizeof(result));
    return result;
}

Patch menu_mouse_position_patch() {
    // Replace the normalization of a Win32 mouse position. Leave CNF's
    // clipping and the rest of the game's click/drag handling in place.
    std::vector<Byte> before{
        0x66, 0x41, 0x0f, 0x6e, 0xc4, 0x66, 0x41, 0x0f, 0xc4, 0xc7, 0x01,
        0x66, 0x0f, 0x61, 0xc0, 0xf3, 0x0f, 0x2a, 0xc8, 0x66, 0x0f, 0x72, 0xe0, 0x10,
        0xf3, 0x0f, 0x2a, 0xd1, 0x0f, 0x5b, 0xc0, 0x0f, 0x14, 0xd1, 0x0f, 0x5e, 0xc2,
    };
    std::vector<Byte> after{
        0x89, 0xc2,                            // mov edx, eax (client width)
        0x41, 0x89, 0xc8,                      // mov r8d, ecx (client height)
        0x44, 0x89, 0xf9,                      // mov ecx, r15d (packed mouse position)
        0x41, 0x89, 0xf9,                      // mov r9d, edi (window message)
        0x48, 0xb8,                            // mov rax, normalize_menu_mouse_position
    };
    append(after, reinterpret_cast<std::uintptr_t>(normalize_menu_mouse_position));
    after.insert(after.end(), {0xff, 0xd0, 0x66, 0x48, 0x0f, 0x6e, 0xc0}); // call rax; movq xmm0, rax
    after.resize(before.size(), 0x90);
    return {host_layout.mouse_normalize, std::move(before), std::move(after)};
}

bool seed_map_mouse() {
    const HWND window = game_window.load(std::memory_order_relaxed);
    POINT cursor{};
    RECT area{};
    if (!window || window != GetForegroundWindow() || !GetCursorPos(&cursor) ||
        !ScreenToClient(window, &cursor) || !GetClientRect(window, &area) || area.right <= 0 || area.bottom <= 0) {
        return false;
    }

    // The map's mouse cache uses the same normalized 16:9 coordinates as the menu input handler.
    const float x = static_cast<float>(cursor.x) / area.right;
    const float y = static_cast<float>(cursor.y) / area.bottom;
    const float coordinates[]{
        std::clamp(menu_mouse_x(x), 0.0f, 1.0f),
        std::clamp(y, 0.0f, 1.0f),
    };
    LONG64 packed;
    std::memcpy(&packed, coordinates, sizeof(packed));
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(host + host_layout.mouse_xy), packed);
    set_map_mouse_active(true);
    return true;
}

bool use_map_mouse(Byte* handler, Byte* camera) {
    thread_local Byte* previous_handler = nullptr;
    thread_local Byte* previous_camera = nullptr;
    thread_local bool was_using_mouse = false;
    thread_local Byte controller_camera_mode = 0;
    if (previous_handler != handler || previous_camera != camera) {
        previous_handler = handler;
        previous_camera = camera;
        was_using_mouse = false;
    }
    const bool mouse = last_device.load(std::memory_order_relaxed) == InputDevice::mouse;
    const bool active = mouse && host[host_layout.map_helpers] != 0 &&
        (_InterlockedCompareExchange8(reinterpret_cast<volatile char*>(host + host_layout.mouse_active), 0, 0) != 0 ||
         seed_map_mouse());
    if (active && !was_using_mouse) {
        controller_camera_mode = camera[0x48b];
        was_using_mouse = true;
    }
    if (!mouse) set_map_mouse_active(false);
    if (!mouse && was_using_mouse) {
        using Center = void (*)(Byte*);
        using SetActive = void (*)(Byte*, Byte);
        camera[0x48b] = controller_camera_mode;
        reinterpret_cast<Center>(title_image + game_layout.map_center)(handler);
        reinterpret_cast<SetActive>(title_image + game_layout.map_set_active)(handler, 0);
        was_using_mouse = false;
    }
    return active;
}

Patch map_mouse_update_patch(const MappedImage& image) {
    // Keep CNF's active-map check, mouse path and controller path.
    const auto site = host_layout.map_update;
    auto before = current_bytes(image, site, 30);
    std::vector<Byte> after{0x48, 0x89, 0xf9, 0x48, 0x89, 0xda, 0x48, 0xb8}; // mov rcx, rdi; mov rdx, rbx; mov rax, ...
    append(after, reinterpret_cast<std::uintptr_t>(use_map_mouse));
    after.insert(after.end(), {0xff, 0xd0, 0x84, 0xc0, 0x0f, 0x84}); // call rax; test al, al; jz ...
    append(after, displacement(host_layout.map_controller_path, site + static_cast<std::uint32_t>(after.size()) + 4));
    after.resize(before.size(), 0x90);
    return {site, std::move(before), std::move(after)};
}

bool add_resolution_patches(const MappedImage& image, std::vector<Patch>& patches) {
    const auto data = image.section(".rdata");
    const auto tables = find_matches(image, data,
        "33 38 34 30 78 32 31 36 30 32 35 36 30 78 31 34 34 30 31 39 32 30 78 31 30 38 30 "
        "31 36 36 34 78 39 33 36 31 32 38 30 78 37 32 30 00");
    struct Entry {
        const Byte* name;
        std::size_t length;
        double packed;
    };
    constexpr DisplayMode modes[]{{3840, 2160}, {2560, 1440}, {1920, 1080}, {1664, 936}, {1280, 720}};
    constexpr std::size_t lengths[]{9, 9, 9, 8, 8};
    // Keep the length of CNF's Rust string slice and update its paired packed dimensions.
    const auto selected = std::strlen(resolution) == 8 ? 3u : 1u;
    std::vector<Byte> packed;
    append(packed, static_cast<double>((output.width << 16) | output.height));
    const auto before = patches.size();
    for (const auto names : tables) {
        constexpr std::uint32_t names_size = 44;
        for (auto rows = names + names_size; rows < names + names_size + alignof(Entry); ++rows) {
            if (!data.contains(rows, std::size(modes) * sizeof(Entry))) break;
            auto name = names;
            bool identical = true;
            for (std::size_t i = 0; i < std::size(modes); ++i) {
                const auto row = image.read<Entry>(rows + static_cast<std::uint32_t>(i * sizeof(Entry)));
                if (row.name != image.base + name || row.length != lengths[i] ||
                    row.packed != static_cast<double>((modes[i].width << 16) | modes[i].height)) {
                    identical = false;
                    break;
                }
                name += static_cast<std::uint32_t>(lengths[i]);
            }
            if (!identical) continue;
            const auto row = rows + static_cast<std::uint32_t>(selected * sizeof(Entry));
            const auto label = static_cast<std::uint32_t>(image.read<Entry>(row).name - image.base);
            const auto value = row + static_cast<std::uint32_t>(offsetof(Entry, packed));
            patches.push_back({label, current_bytes(image, label, lengths[selected]),
                {resolution, resolution + lengths[selected]}});
            patches.push_back({value, current_bytes(image, value, sizeof(double)), packed});
            break;
        }
    }
    if (patches.size() != before) return true;
    std::fputs("cnf-ultrawide: CNF resolution tables were not found\n", stderr);
    return false;
}

bool host_patches(const MappedImage& image, std::vector<Patch>& patches) {
    if (!add_resolution_patches(image, patches)) return false;
    std::vector<Byte> mode;
    append(mode, output.width);
    append(mode, output.height);
    const auto presenter = host_layout.presenter;
    // The emulated DXGI output must advertise the same mode as the title's SDR table.
    patches.push_back({host_layout.output_mode, {0x00, 0x0f, 0x00, 0x00, 0x70, 0x08, 0x00, 0x00}, mode});
    // Keep the primary plane's width and height in the presenter. Overlays are still blended.
    if (host_layout.presenter_v45) {
        // larp 4.5: cmova r12d/r15d at these offsets of the plane loop.
        patches.insert(patches.end(), {
            {presenter + 0x0b, {0x45, 0x0f, 0x47, 0xe1}, {0x90, 0x90, 0x90, 0x90}},
            {presenter + 0x12, {0x45, 0x0f, 0x47, 0xfa}, {0x90, 0x90, 0x90, 0x90}},
            {presenter + 0x20, {0x45, 0x0f, 0x47, 0xe1}, {0x90, 0x90, 0x90, 0x90}},
            {presenter + 0x27, {0x45, 0x0f, 0x47, 0xfa}, {0x90, 0x90, 0x90, 0x90}},
            {presenter + 0x4f, {0x44, 0x0f, 0x47, 0xe2}, {0x90, 0x90, 0x90, 0x90}},
            {presenter + 0x56, {0x44, 0x0f, 0x47, 0xf9}, {0x90, 0x90, 0x90, 0x90}},
        });
    } else {
        patches.insert(patches.end(), {
            {presenter + 0x0b, {0x41, 0x0f, 0x47, 0xf8}, {0x90, 0x90, 0x90, 0x90}},
            {presenter + 0x12, {0x45, 0x0f, 0x47, 0xf9}, {0x90, 0x90, 0x90, 0x90}},
            {presenter + 0x20, {0x41, 0x0f, 0x47, 0xf8}, {0x90, 0x90, 0x90, 0x90}},
            {presenter + 0x27, {0x45, 0x0f, 0x47, 0xf9}, {0x90, 0x90, 0x90, 0x90}},
            {presenter + 0x4c, {0x0f, 0x47, 0xf9}, {0x90, 0x90, 0x90}},
            {presenter + 0x52, {0x44, 0x0f, 0x47, 0xf8}, {0x90, 0x90, 0x90, 0x90}},
        });
    }
    patches.push_back({host_layout.controller, controller_prologue_for(host_layout.controller_v45),
        absolute_jump(reinterpret_cast<std::uintptr_t>(track_controller))});
    // Sites larp 4.5 changed are patched only when found (stage 2 of the port).
    if (host_layout.composite) patches.push_back(composite_viewport_patch(image));
    if (host_layout.mouse_normalize) patches.push_back(menu_mouse_position_patch());
    if (host_layout.map_verified) {
        const auto resume_branch = host_layout.map_resume + 2;
        patches.push_back(map_mouse_update_patch(image));
        // The lock's slow path also rejoins the map update.
        patches.push_back({resume_branch, relative(host_layout.map_update + 15, resume_branch + 4),
            relative(host_layout.map_update, resume_branch + 4)});
    }
    return true;
}

const Byte* menu_reason() {
    // CNF's menu-mouse predicate returns a Rust &str in RAX/RDX, or a null RAX.
    using MenuState = const Byte* (*)();
    if (!host_layout.menu_state) return nullptr;
    __try {
        return reinterpret_cast<MenuState>(host + host_layout.menu_state)();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

constexpr std::string_view fullscreen_states[]{
    "frontend", "map", "pause_menu", "menu_pause", "user_pause", "sys_pause", "shop_menu", "modal",
    // larp 4.5 names: the loading screens report no_local_player.
    "hud_pause_menu", "hud_shop_menu", "extra_pause", "no_local_player",
};

// The fullscreen state CNF reports as its index in fullscreen_states, or none or other.
constexpr int menu_none = -1;
constexpr int menu_other = -2;

int menu_state() {
    const auto state = menu_reason();
    if (!state) return menu_none;
    const auto offset = reinterpret_cast<std::uintptr_t>(state) - reinterpret_cast<std::uintptr_t>(host);
    if (offset > UINT32_MAX) return menu_other;
    // Rust strings in the executable's read-only data are not NUL terminated.
    for (int i = 0; i < static_cast<int>(std::size(fullscreen_states)); ++i) {
        const auto reason = fullscreen_states[i];
        if (host_layout.read_only_data.contains(static_cast<std::uint32_t>(offset), reason.size()) &&
            std::memcmp(state, reason.data(), reason.size()) == 0) return i;
    }
    return menu_other;
}

bool fullscreen_menu() {
    return menu_state() >= 0;
}

bool photo_mode_active() {
    if (!game_layout.script_threads) return false;
    constexpr std::uint32_t photo_script = 0xe1b6886f; // joaat("photomode")
    constexpr std::size_t script_hash = 0x2b8;
    constexpr std::size_t thread_state = 0x344;
    constexpr std::size_t thread_id = 0x348;
    __try {
        const auto count = *reinterpret_cast<const volatile std::uint16_t*>(title_image + game_layout.script_thread_count);
        const auto list = *reinterpret_cast<const Byte* const* volatile*>(title_image + game_layout.script_threads);
        if (!list || count > 4096) return false;
        for (std::uint16_t i = 0; i < count; ++i) {
            const auto thread = list[i];
            // A thread can enter or leave the list while the window worker is reading it.
            if (thread && *reinterpret_cast<const volatile std::uint32_t*>(thread + script_hash) == photo_script &&
                *reinterpret_cast<const volatile std::uint32_t*>(thread + thread_id) != 0) {
                const auto state = *reinterpret_cast<const volatile Byte*>(thread + thread_state);
                if (state < 4 || state > 7) return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

HWND make_bar(HWND owner) {
    const auto bar = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        bar_class, L"", WS_POPUP, 0, 0, 0, 0, owner, nullptr, self, nullptr);
    if (bar && !SetLayeredWindowAttributes(bar, 0, 255, LWA_ALPHA)) {
        DestroyWindow(bar);
        return nullptr;
    }
    return bar;
}

void fit_native_window(HWND window) {
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info)) return;
    const RECT& rect = info.rcMonitor;
    const auto width = static_cast<int>(output.width);
    const auto height = static_cast<int>(output.height);
    if (rect.right - rect.left != width || rect.bottom - rect.top != height) return;

    const auto style = GetWindowLongPtrW(window, GWL_STYLE);
    if (style & WS_THICKFRAME || style & WS_CAPTION) {
        SetWindowLongPtrW(window, GWL_STYLE, (style & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW)) | WS_POPUP);
    }
    SetWindowPos(window, nullptr, rect.left, rect.top, width, height,
        SWP_ASYNCWINDOWPOS | SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE);
}

DWORD WINAPI window_worker(void*) {
    WNDCLASSW bar_window{};
    bar_window.lpfnWndProc = DefWindowProcW;
    bar_window.hInstance = self;
    bar_window.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    bar_window.lpszClassName = bar_class;
    const auto bars_registered = RegisterClassW(&bar_window) != 0;
    const auto monitor_dpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HWND game = nullptr;
    HWND left = nullptr;
    HWND right = nullptr;
    bool was_visible = false;
    bool was_photo_mode = false;
    int previous_state = menu_none;
    RECT previous{};
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        // Publish the layout for the compositor. CNF reports gameplay as no menu state; the title
        // and loading screens report another state, and their artwork stays centered.
        const int state = menu_state();
        const bool menu = state >= 0;
        const bool photo_script = menu && photo_mode_active();
        hud_layout.store(photo_script ? HudLayout::photo : state == menu_none ? HudLayout::gameplay : HudLayout::centered,
            std::memory_order_relaxed);
        if (state != previous_state) {
            const auto name = [](int value) -> std::string_view {
                return value >= 0 ? fullscreen_states[value] : value == menu_none ? "none" : "other";
            };
            const auto from = name(previous_state);
            const auto to = name(state);
            std::fprintf(stderr, "cnf-ultrawide: menu state %.*s -> %.*s\n",
                static_cast<int>(from.size()), from.data(), static_cast<int>(to.size()), to.data());
            previous_state = state;
        }
        const HWND active = GetForegroundWindow();
        DWORD pid = 0;
        GetWindowThreadProcessId(active, &pid);
        RECT area{};
        if (pid == GetCurrentProcessId() && GetWindow(active, GW_OWNER) == nullptr &&
            GetClientRect(active, &area) && area.right >= 640 && area.bottom >= 360 && game != active) {
            wchar_t title[64]{};
            GetWindowTextW(active, title, static_cast<int>(sizeof(title) / sizeof(*title)));
            if (std::wcsncmp(title, L"Americas | larp", 15) != 0) {
                Sleep(16);
                continue;
            }
            if (left) DestroyWindow(left);
            if (right) DestroyWindow(right);
            game = active;
            game_window.store(game, std::memory_order_relaxed);
            fit_native_window(game);
            if (bars_registered) {
                left = make_bar(game);
                right = make_bar(game);
            }
            if (!left || !right) std::fputs("cnf-ultrawide: could not create the fullscreen UI bars\n", stderr);
            was_visible = false;
        }

        bool visible = false;
        bool photo_mode = false;
        if (left && right && active == game && IsWindowVisible(game) && !IsIconic(game) && GetClientRect(game, &area)) {
            const int center = MulDiv(area.right, static_cast<int>(output.ui_width()), static_cast<int>(output.width));
            const bool fullscreen = area.right > center && menu;
            photo_mode = fullscreen && photo_script;
            if (fullscreen && !photo_mode) {
                POINT origin{};
                ClientToScreen(game, &origin);
                OffsetRect(&area, origin.x, origin.y);
                const int margin_left = (area.right - area.left - center) / 2;
                const int margin_right = area.right - area.left - center - margin_left;
                if (!was_visible || !EqualRect(&area, &previous)) {
                    constexpr auto flags = SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
                    const auto first = SetWindowPos(left, HWND_TOP, area.left, area.top, margin_left, area.bottom - area.top, flags);
                    const auto second = SetWindowPos(right, HWND_TOP, area.right - margin_right, area.top, margin_right, area.bottom - area.top, flags);
                    if (first && second) {
                        previous = area;
                        if (!was_visible) std::fprintf(stderr, "cnf-ultrawide: fullscreen UI, bars %d/%d px\n", margin_left, margin_right);
                    } else {
                        ShowWindow(left, SW_HIDE);
                        ShowWindow(right, SW_HIDE);
                        was_visible = false;
                        continue;
                    }
                }
                visible = true;
            }
        }
        if (photo_mode && !was_photo_mode) std::fputs("cnf-ultrawide: photo mode script active, side bars hidden\n", stderr);
        was_photo_mode = photo_mode;
        if (!visible && was_visible) {
            ShowWindow(left, SW_HIDE);
            ShowWindow(right, SW_HIDE);
        }
        was_visible = visible;
        if (game && !IsWindow(game)) break;
        Sleep(16);
    }
    if (left) DestroyWindow(left);
    if (right) DestroyWindow(right);
    game_window.store(nullptr, std::memory_order_relaxed);
    if (bars_registered) UnregisterClassW(bar_class, self);
    if (monitor_dpi) SetThreadDpiAwarenessContext(monitor_dpi);
    return 0;
}

bool is_game_image(const MappedImage& image) {
    if (!image.header) return false;
    constexpr char game_name[] = "game_scarlett_master.exe";
    const auto& optional = image.header->OptionalHeader;
    const auto exports = optional.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
    if (!exports || exports >= optional.SizeOfImage || sizeof(IMAGE_EXPORT_DIRECTORY) > optional.SizeOfImage - exports) {
        return false;
    }
    const auto info = image.read<IMAGE_EXPORT_DIRECTORY>(exports);
    return info.Name < optional.SizeOfImage && sizeof(game_name) <= optional.SizeOfImage - info.Name &&
        _strnicmp(reinterpret_cast<const char*>(image.base + info.Name), game_name, sizeof(game_name)) == 0;
}

HMODULE WINAPI map_image(LPCWSTR path, HANDLE file, DWORD flags) {
    const HMODULE module = load_image(path, file, flags);
    if (!module || !path || title_image || (reinterpret_cast<std::uintptr_t>(module) & 3)) return module;
    const auto* leaf = std::wcsrchr(path, L'\\');
    leaf = leaf ? leaf + 1 : path;
    const auto* suffix = std::wcsrchr(leaf, L'.');
    if (!suffix || _wcsicmp(suffix, L".dll") != 0 || _wcsnicmp(leaf, L"larp-image-", 11) != 0) return module;

    const MappedImage image(reinterpret_cast<Byte*>(module));
    if (!is_game_image(image)) return module;
    const MappedImage runner(host);
    std::vector<Patch> runner_patches;
    if (!select_output_mode() || !resolve_host_layout(runner, host_layout, output.super_ultrawide()) ||
        !resolve_game_layout(image, game_layout, host_layout.composite_arguments_verified) ||
        !host_patches(runner, runner_patches) ||
        !validate_patches(runner, runner_patches)) {
        std::fputs("cnf-ultrawide: layout not recognized; starting with original display and input settings\n", stderr);
        return module;
    }

    read_settings();
    const auto code = allocate_game_code(image);
    if (!code) {
        std::fputs("cnf-ultrawide: could not allocate nearby code; starting with original display and input settings\n", stderr);
        return module;
    }
    const auto title_patches = game_patches(image, code);
    DWORD old_protection;
    if (!validate_patches(image, title_patches) ||
        !VirtualProtect(code, game_code_size, PAGE_EXECUTE_READ, &old_protection) ||
        !FlushInstructionCache(GetCurrentProcess(), code, game_code_size) || !prepare_controller_reader()) {
        VirtualFree(code, 0, MEM_RELEASE);
        std::fputs("cnf-ultrawide: setup failed; starting with original display and input settings\n", stderr);
        return module;
    }
    if (!SetEnvironmentVariableA("LARP_RESOLUTION", resolution) ||
        !apply_patches(image.base, title_patches) || !apply_patches(host, runner_patches)) {
        std::fputs("cnf-ultrawide: could not apply the prepared changes; startup stopped\n", stderr);
        FreeLibrary(module);
        SetLastError(ERROR_INVALID_DATA);
        return nullptr;
    }
    title_image = image.base;
    std::fprintf(stderr, "cnf-ultrawide: native %s applied to the mapped game\n", resolution);
    std::fprintf(stderr, "cnf-ultrawide: settings: fov_scale %.2f, HUD %u px wide (%.3f:1), hud_edge %.2f\n",
        settings.fov_scale, hud_width, static_cast<double>(hud_width) / output.height, settings.hud_edge);
    if (game_layout.ui_safe_area_branch) {
        std::fputs("cnf-ultrawide: the 32:9 UI uses the compositor for horizontal fitting\n", stderr);
    }
    if (game_layout.photo_capture_aspect.front()) {
        std::fputs("cnf-ultrawide: photo capture uses the ultrawide output aspect\n", stderr);
    }
    if (const auto worker = CreateThread(nullptr, 0, window_worker, nullptr, 0, nullptr)) CloseHandle(worker);
    return module;
}

template<class Function>
Function* import_slot(std::uint32_t imports, const char* library, const char* symbol) {
    const auto* import = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(host + imports);
    for (; import->Name; ++import) {
        if (_stricmp(reinterpret_cast<const char*>(host + import->Name), library) != 0) continue;
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(host + import->OriginalFirstThunk);
        auto* slots = reinterpret_cast<Function*>(host + import->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const auto* name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(host + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(name->Name), symbol) == 0) return slots;
        }
    }
    return nullptr;
}

bool install_hooks() {
    host = reinterpret_cast<Byte*>(GetModuleHandleW(nullptr));
    const MappedImage image(host);
    if (!image.header) return false;

    const auto imports = image.header->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!imports) return false;
    const auto loader = import_slot<LoadImage>(imports, "kernel32.dll", "LoadLibraryExW");
    const auto raw_input = import_slot<GetRawInput>(imports, "user32.dll", "GetRawInputData");
    if (!loader || !raw_input) return false;
    load_image = *loader;
    get_raw_input = *raw_input;
    const LoadImage loader_hook = map_image;
    const GetRawInput raw_input_hook = track_mouse;
    return write_memory(raw_input, &raw_input_hook, sizeof(raw_input_hook)) &&
        write_memory(loader, &loader_hook, sizeof(loader_hook));
}

FARPROC system_dxgi(const char* symbol) {
    static const HMODULE library = []() -> HMODULE {
        wchar_t path[MAX_PATH];
        const auto len = GetSystemDirectoryW(path, MAX_PATH);
        if (!len || len + 10 >= MAX_PATH) return nullptr;
        std::memcpy(path + len, L"\\dxgi.dll", sizeof(L"\\dxgi.dll"));
        return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }();
    return library && library != self ? GetProcAddress(library, symbol) : nullptr;
}

} // namespace

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    self = instance;
    wchar_t enabled[2]{};
    if (GetEnvironmentVariableW(L"CNF_ULTRAWIDE", enabled, 2) != 1 || enabled[0] != L'1') return TRUE;
    if (!install_hooks()) {
        constexpr char message[] = "cnf-ultrawide: CNF imports not recognized; mod inactive\n";
        DWORD written;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), message, sizeof(message) - 1, &written, nullptr);
    }
    return TRUE;
}

#define FORWARD(name, params, args) \
    extern "C" __declspec(dllexport) HRESULT WINAPI name params { \
        using Function = HRESULT (WINAPI*) params; \
        const auto function = reinterpret_cast<Function>(system_dxgi(#name)); \
        return function ? function args : E_FAIL; \
    }

FORWARD(CreateDXGIFactory, (REFIID iid, void** out), (iid, out))
FORWARD(CreateDXGIFactory1, (REFIID iid, void** out), (iid, out))
FORWARD(CreateDXGIFactory2, (UINT flags, REFIID iid, void** out), (flags, iid, out))
FORWARD(DXGIGetDebugInterface1, (UINT flags, REFIID iid, void** out), (flags, iid, out))
FORWARD(DXGIDeclareAdapterRemovalSupport, (), ())
