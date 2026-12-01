#include "Capture.hpp"

#include "ext-foreign-toplevel-list-v1-client.h"
#include "ext-image-capture-source-v1-client.h"
#include "ext-image-copy-capture-v1-client.h"
#include "ext-workspace-v1-client.h"
#include "hyprland-toplevel-mapping-v1-client.h"
#include "hyprland-workspace-image-capture-source-v1-client.h"
#include "xdg-output-unstable-v1-client.h"

#include <algorithm>
#include <array>
#include <cairo/cairo.h>
#include <chrono>
#include <cmath>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>

namespace picker {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr std::array<uint32_t, 8> Formats{
    WL_SHM_FORMAT_ARGB8888, WL_SHM_FORMAT_XRGB8888,
    WL_SHM_FORMAT_ABGR8888, WL_SHM_FORMAT_XBGR8888,
    WL_SHM_FORMAT_XRGB2101010, WL_SHM_FORMAT_XBGR2101010,
    WL_SHM_FORMAT_ARGB2101010, WL_SHM_FORMAT_ABGR2101010,
};

struct Output {
    wl_output* proxy;
    std::string name;
    std::string description;
    zxdg_output_v1* logicalOutput = nullptr;
    MonitorGeometry geometry{};
    bool hasPosition = false;
};

struct WorkspaceGroup {
    std::set<wl_output*> outputs;
    std::set<ext_workspace_handle_v1*> workspaces;
};

struct Window {
    hyprland_toplevel_window_mapping_handle_v1* mapping = nullptr;
    uint64_t address = 0;
};

struct Buffer {
    wl_buffer* proxy = nullptr;
    unsigned char* data = nullptr;
    size_t bytes = 0;
    int width = 0;
    int height = 0;
    uint32_t format = WL_SHM_FORMAT_XRGB8888;

    ~Buffer() { reset(); }

    void reset() {
        if (proxy)
            wl_buffer_destroy(proxy);
        if (data)
            munmap(data, bytes);
        proxy = nullptr;
        data = nullptr;
    }

    bool allocate(wl_shm* shm, uint32_t w, uint32_t h, uint32_t fmt) {
        reset();
        const uint64_t size = uint64_t(w) * h * 4;
        if (!w || !h || w > 16384 || h > 16384 || size > 128 * 1024 * 1024)
            return false;
        const int fd = memfd_create("hyprsharepicker-frame", MFD_CLOEXEC);
        if (fd < 0)
            return false;
        if (ftruncate(fd, size) == 0) {
            void* memory = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (memory != MAP_FAILED) {
                data = static_cast<unsigned char*>(memory);
                bytes = size;
                width = w;
                height = h;
                format = fmt;
                auto* pool = wl_shm_create_pool(shm, fd, bytes);
                proxy = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, format);
                wl_shm_pool_destroy(pool);
            }
        }
        close(fd);
        return proxy != nullptr;
    }

    std::vector<uint8_t> thumbnail(uint32_t transform) const {
        const bool quarterTurn = transform & 1;
        const int uprightWidth = quarterTurn ? height : width;
        const int uprightHeight = quarterTurn ? width : height;
        const double scale = std::min({384.0 / uprightWidth, 240.0 / uprightHeight, 1.0});
        const int thumbWidth = std::max(1, int(std::lround(uprightWidth * scale)));
        const int thumbHeight = std::max(1, int(std::lround(uprightHeight * scale)));

        const bool alpha = format == WL_SHM_FORMAT_ARGB8888 || format == WL_SHM_FORMAT_ABGR8888;
        const bool deepColor = format == WL_SHM_FORMAT_XRGB2101010 || format == WL_SHM_FORMAT_XBGR2101010 ||
                               format == WL_SHM_FORMAT_ARGB2101010 || format == WL_SHM_FORMAT_ABGR2101010;
        const auto pixelFormat = deepColor ? CAIRO_FORMAT_RGB30 : alpha ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24;
        auto* input = cairo_image_surface_create_for_data(data, pixelFormat, width, height, width * 4);
        auto* output = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, thumbWidth, thumbHeight);
        auto* context = cairo_create(output);
        cairo_translate(context, thumbWidth / 2.0, thumbHeight / 2.0);
        cairo_scale(context, double(thumbWidth) / uprightWidth, double(thumbHeight) / uprightHeight);
        if (transform >= WL_OUTPUT_TRANSFORM_FLIPPED)
            cairo_scale(context, -1, 1);
        cairo_rotate(context, (transform & 3) * std::acos(-1.0) / 2.0);
        cairo_set_source_surface(context, input, -width / 2.0, -height / 2.0);
        cairo_pattern_set_filter(cairo_get_source(context), CAIRO_FILTER_BILINEAR);
        cairo_paint(context);
        cairo_destroy(context);
        cairo_surface_destroy(input);

        if (format == WL_SHM_FORMAT_ABGR8888 || format == WL_SHM_FORMAT_XBGR8888 ||
            format == WL_SHM_FORMAT_XBGR2101010 || format == WL_SHM_FORMAT_ABGR2101010) {
            cairo_surface_flush(output);
            auto* pixels = reinterpret_cast<uint32_t*>(cairo_image_surface_get_data(output));
            const int stride = cairo_image_surface_get_stride(output) / 4;
            for (int y = 0; pixels && y < thumbHeight; ++y) {
                for (int x = 0; x < thumbWidth; ++x) {
                    auto& pixel = pixels[y * stride + x];
                    pixel = (pixel & 0xFF00FF00) | ((pixel & 0x00FF0000) >> 16) | ((pixel & 0x000000FF) << 16);
                }
            }
            cairo_surface_mark_dirty(output);
        }

        std::vector<uint8_t> png;
        const auto result = cairo_surface_write_to_png_stream(output, [](void* context, const unsigned char* bytes, unsigned int size) {
            auto& png = *static_cast<std::vector<uint8_t>*>(context);
            png.insert(png.end(), bytes, bytes + size);
            return CAIRO_STATUS_SUCCESS;
        }, &png);
        cairo_surface_destroy(output);
        if (result != CAIRO_STATUS_SUCCESS)
            png.clear();
        return png;
    }
};

struct Preview {
    Source choice;
    Capture::ImageCallback image;
    std::function<bool()> visible;
    ext_image_copy_capture_session_v1* session = nullptr;
    ext_image_copy_capture_frame_v1* frame = nullptr;
    Buffer buffer;
    uint32_t width = 0, height = 0, transform = 0;
    size_t formatIndex = Formats.size(), pendingFormatIndex = Formats.size();
    std::vector<uint8_t> lastImage;
    bool constraintsReady = false, changed = false, unavailable = false;
    Clock::time_point retryAt{};
    std::optional<Clock::time_point> started;

    Preview(const Source& source, Capture::ImageCallback callback, std::function<bool()> visible)
        : choice(source), image(std::move(callback)), visible(std::move(visible)) {}
    ~Preview() { reset(); }

    void finishFrame() {
        if (frame)
            ext_image_copy_capture_frame_v1_destroy(frame);
        frame = nullptr;
    }

    void reset() {
        finishFrame();
        if (session)
            ext_image_copy_capture_session_v1_destroy(session);
        session = nullptr;
        buffer.reset();
        constraintsReady = false;
        formatIndex = pendingFormatIndex = Formats.size();
        lastImage.clear();
    }

    void missing() {
        if (!unavailable) {
            unavailable = true;
            lastImage.clear();
            image({});
        }
    }

    void start(ext_image_copy_capture_manager_v1* manager, ext_image_capture_source_v1* source) {
        session = ext_image_copy_capture_manager_v1_create_session(manager, source, 0);
        ext_image_capture_source_v1_destroy(source);
        static constexpr ext_image_copy_capture_session_v1_listener listener{
            .buffer_size = [](void* data, auto*, uint32_t width, uint32_t height) {
                auto& self = *static_cast<Preview*>(data);
                self.width = width;
                self.height = height;
            },
            .shm_format = [](void* data, auto*, uint32_t format) {
                auto& self = *static_cast<Preview*>(data);
                const auto match = std::ranges::find(Formats, format);
                self.pendingFormatIndex = std::min(self.pendingFormatIndex, static_cast<size_t>(match - Formats.begin()));
            },
            .dmabuf_device = [](void*, auto*, wl_array*) {},
            .dmabuf_format = [](void*, auto*, uint32_t, wl_array*) {},
            .done = [](void* data, auto*) {
                auto& self = *static_cast<Preview*>(data);
                self.formatIndex = self.pendingFormatIndex;
                self.pendingFormatIndex = Formats.size();
                self.constraintsReady = true;
            },
            .stopped = [](void* data, auto*) {
                auto& self = *static_cast<Preview*>(data);
                self.reset();
                self.missing();
                self.retryAt = Clock::now() + 1s;
            },
        };
        ext_image_copy_capture_session_v1_add_listener(session, &listener, this);
    }

    void request(wl_shm* shm) {
        if (!constraintsReady || frame)
            return;
        if (formatIndex == Formats.size()) {
            missing();
            return;
        }
        const uint32_t format = Formats[formatIndex];
        const bool needsBuffer = !buffer.proxy || buffer.width != int(width) || buffer.height != int(height) || buffer.format != format;
        if (needsBuffer && !buffer.allocate(shm, width, height, format)) {
            missing();
            retryAt = Clock::now() + 1s;
            return;
        }

        changed = lastImage.empty() || needsBuffer;
        frame = ext_image_copy_capture_session_v1_create_frame(session);
        static constexpr ext_image_copy_capture_frame_v1_listener listener{
            .transform = [](void* data, auto*, uint32_t value) {
                auto& self = *static_cast<Preview*>(data);
                self.changed |= value != self.transform;
                self.transform = value;
            },
            .damage = [](void* data, auto*, int32_t, int32_t, int32_t width, int32_t height) {
                static_cast<Preview*>(data)->changed |= width > 0 && height > 0;
            },
            .presentation_time = [](void*, auto*, uint32_t, uint32_t, uint32_t) {},
            .ready = [](void* data, auto*) {
                auto& self = *static_cast<Preview*>(data);
                self.finishFrame();
                if (!self.changed)
                    return;
                auto png = self.buffer.thumbnail(self.transform);
                if (png.empty())
                    self.missing();
                else if (png != self.lastImage) {
                    self.lastImage = std::move(png);
                    self.unavailable = false;
                    self.image(self.lastImage);
                }
            },
            .failed = [](void* data, auto*, uint32_t reason) {
                auto& self = *static_cast<Preview*>(data);
                self.finishFrame();
                if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS)
                    self.buffer.reset();
                self.retryAt = Clock::now() + 400ms;
            },
        };
        ext_image_copy_capture_frame_v1_add_listener(frame, &listener, this);
        ext_image_copy_capture_frame_v1_attach_buffer(frame, buffer.proxy);
        if (needsBuffer)
            ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, width, height);
        ext_image_copy_capture_frame_v1_capture(frame);
    }
};
}

struct Capture::Connection {
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_shm* shm = nullptr;
    ext_image_copy_capture_manager_v1* copy = nullptr;
    ext_output_image_capture_source_manager_v1* outputSource = nullptr;
    ext_foreign_toplevel_image_capture_source_manager_v1* toplevelSource = nullptr;
    hyprland_workspace_image_capture_source_manager_v1* workspaceSource = nullptr;
    ext_workspace_manager_v1* workspaceList = nullptr;
    ext_foreign_toplevel_list_v1* windowList = nullptr;
    hyprland_toplevel_mapping_manager_v1* mapping = nullptr;
    zxdg_output_manager_v1* outputManager = nullptr;
    std::map<uint32_t, Output> outputs;
    std::map<ext_workspace_handle_v1*, std::string> workspaces;
    std::map<ext_workspace_group_handle_v1*, WorkspaceGroup> groups;
    std::map<ext_foreign_toplevel_handle_v1*, Window> windows;
    std::vector<std::unique_ptr<Preview>> previews;

    template<typename T>
    T* bind(uint32_t id, const wl_interface& interface, uint32_t version = 1) {
        return static_cast<T*>(wl_registry_bind(registry, id, &interface, version));
    }

    void addLogicalOutput(Output& output) {
        output.logicalOutput = zxdg_output_manager_v1_get_xdg_output(outputManager, output.proxy);
        static constexpr zxdg_output_v1_listener listener{
            .logical_position = [](void* data, auto*, int32_t x, int32_t y) {
                auto& output = *static_cast<Output*>(data);
                output.geometry.x = x;
                output.geometry.y = y;
                output.hasPosition = true;
            },
            .logical_size = [](void* data, auto*, int32_t width, int32_t height) {
                auto& geometry = static_cast<Output*>(data)->geometry;
                geometry.width = width;
                geometry.height = height;
            },
            .done = [](void*, auto*) {},
            .name = [](void*, auto*, const char*) {},
            .description = [](void*, auto*, const char*) {},
        };
        zxdg_output_v1_add_listener(output.logicalOutput, &listener, &output);
    }

    void addOutput(uint32_t id) {
        auto* output = bind<wl_output>(id, wl_output_interface, 4);
        auto& data = outputs.try_emplace(id, Output{output, {}, {}}).first->second;
        static constexpr wl_output_listener listener{
            .geometry = [](void*, auto*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t) {},
            .mode = [](void*, auto*, uint32_t, int32_t, int32_t, int32_t) {},
            .done = [](void*, auto*) {},
            .scale = [](void*, auto*, int32_t) {},
            .name = [](void* data, auto*, const char* name) { static_cast<Output*>(data)->name = name; },
            .description = [](void* data, auto*, const char* description) { static_cast<Output*>(data)->description = description; },
        };
        wl_output_add_listener(output, &listener, &data);
        if (outputManager)
            addLogicalOutput(data);
    }

    void addWindow(ext_foreign_toplevel_handle_v1* handle) {
        windows.try_emplace(handle);
        static constexpr ext_foreign_toplevel_handle_v1_listener listener{
            .closed = [](void* data, auto* handle) {
                auto& windows = static_cast<Connection*>(data)->windows;
                const auto window = windows.find(handle);
                if (window->second.mapping)
                    hyprland_toplevel_window_mapping_handle_v1_destroy(window->second.mapping);
                windows.erase(window);
                ext_foreign_toplevel_handle_v1_destroy(handle);
            },
            .done = [](void*, auto*) {},
            .title = [](void*, auto*, const char*) {},
            .app_id = [](void*, auto*, const char*) {},
            .identifier = [](void*, auto*, const char*) {},
        };
        ext_foreign_toplevel_handle_v1_add_listener(handle, &listener, this);
        if (!mapping)
            return;
        auto& window = windows.at(handle);
        window.mapping = hyprland_toplevel_mapping_manager_v1_get_window_for_toplevel(mapping, handle);
        static constexpr hyprland_toplevel_window_mapping_handle_v1_listener mappingListener{
            .window_address = [](void* data, auto* mapping, uint32_t high, uint32_t low) {
                auto& window = *static_cast<Window*>(data);
                window.address = (uint64_t(high) << 32) | low;
                window.mapping = nullptr;
                hyprland_toplevel_window_mapping_handle_v1_destroy(mapping);
            },
            .failed = [](void* data, auto* mapping) {
                static_cast<Window*>(data)->mapping = nullptr;
                hyprland_toplevel_window_mapping_handle_v1_destroy(mapping);
            },
        };
        hyprland_toplevel_window_mapping_handle_v1_add_listener(window.mapping, &mappingListener, &window);
    }

    void addWorkspace(ext_workspace_handle_v1* workspace) {
        workspaces.try_emplace(workspace);
        static constexpr ext_workspace_handle_v1_listener listener{
            .id = [](void*, auto*, const char*) {},
            .name = [](void* data, auto* workspace, const char* name) { static_cast<Connection*>(data)->workspaces.at(workspace) = name; },
            .coordinates = [](void*, auto*, wl_array*) {},
            .state = [](void*, auto*, uint32_t) {},
            .capabilities = [](void*, auto*, uint32_t) {},
            .removed = [](void* data, auto* workspace) {
                auto& self = *static_cast<Connection*>(data);
                for (auto& [_, group] : self.groups)
                    group.workspaces.erase(workspace);
                self.workspaces.erase(workspace);
                ext_workspace_handle_v1_destroy(workspace);
            },
        };
        ext_workspace_handle_v1_add_listener(workspace, &listener, this);
    }

    void addGroup(ext_workspace_group_handle_v1* group) {
        groups.try_emplace(group);
        static constexpr ext_workspace_group_handle_v1_listener listener{
            .capabilities = [](void*, auto*, uint32_t) {},
            .output_enter = [](void* data, auto* group, wl_output* output) { static_cast<Connection*>(data)->groups.at(group).outputs.insert(output); },
            .output_leave = [](void* data, auto* group, wl_output* output) { static_cast<Connection*>(data)->groups.at(group).outputs.erase(output); },
            .workspace_enter = [](void* data, auto* group, ext_workspace_handle_v1* workspace) {
                static_cast<Connection*>(data)->groups.at(group).workspaces.insert(workspace);
            },
            .workspace_leave = [](void* data, auto* group, ext_workspace_handle_v1* workspace) {
                static_cast<Connection*>(data)->groups.at(group).workspaces.erase(workspace);
            },
            .removed = [](void* data, auto* group) {
                static_cast<Connection*>(data)->groups.erase(group);
                ext_workspace_group_handle_v1_destroy(group);
            },
        };
        ext_workspace_group_handle_v1_add_listener(group, &listener, this);
    }

    Connection() {
        display = wl_display_connect(nullptr);
        if (!display)
            return;
        registry = wl_display_get_registry(display);
        static constexpr wl_registry_listener listener{
            .global = [](void* data, auto*, uint32_t id, const char* iface, uint32_t version) {
                auto& self = *static_cast<Connection*>(data);
                const std::string_view name{iface};
                if (name == wl_shm_interface.name)
                    self.shm = self.bind<wl_shm>(id, wl_shm_interface);
                else if (name == wl_output_interface.name && version >= 4)
                    self.addOutput(id);
                else if (name == zxdg_output_manager_v1_interface.name) {
                    self.outputManager = self.bind<zxdg_output_manager_v1>(id, zxdg_output_manager_v1_interface, std::min(version, 3u));
                    for (auto& [_, output] : self.outputs)
                        self.addLogicalOutput(output);
                }
                else if (name == ext_image_copy_capture_manager_v1_interface.name)
                    self.copy = self.bind<ext_image_copy_capture_manager_v1>(id, ext_image_copy_capture_manager_v1_interface);
                else if (name == ext_output_image_capture_source_manager_v1_interface.name)
                    self.outputSource = self.bind<ext_output_image_capture_source_manager_v1>(id, ext_output_image_capture_source_manager_v1_interface);
                else if (name == ext_foreign_toplevel_image_capture_source_manager_v1_interface.name)
                    self.toplevelSource = self.bind<ext_foreign_toplevel_image_capture_source_manager_v1>(id, ext_foreign_toplevel_image_capture_source_manager_v1_interface);
                else if (name == hyprland_workspace_image_capture_source_manager_v1_interface.name)
                    self.workspaceSource = self.bind<hyprland_workspace_image_capture_source_manager_v1>(id, hyprland_workspace_image_capture_source_manager_v1_interface);
                else if (name == hyprland_toplevel_mapping_manager_v1_interface.name)
                    self.mapping = self.bind<hyprland_toplevel_mapping_manager_v1>(id, hyprland_toplevel_mapping_manager_v1_interface);
                else if (name == ext_foreign_toplevel_list_v1_interface.name) {
                    self.windowList = self.bind<ext_foreign_toplevel_list_v1>(id, ext_foreign_toplevel_list_v1_interface);
                    static constexpr ext_foreign_toplevel_list_v1_listener windows{
                        .toplevel = [](void* data, auto*, auto* handle) { static_cast<Connection*>(data)->addWindow(handle); },
                        .finished = [](void*, auto*) {},
                    };
                    ext_foreign_toplevel_list_v1_add_listener(self.windowList, &windows, &self);
                } else if (name == ext_workspace_manager_v1_interface.name) {
                    self.workspaceList = self.bind<ext_workspace_manager_v1>(id, ext_workspace_manager_v1_interface);
                    static constexpr ext_workspace_manager_v1_listener workspaces{
                        .workspace_group = [](void* data, auto*, auto* group) { static_cast<Connection*>(data)->addGroup(group); },
                        .workspace = [](void* data, auto*, auto* workspace) { static_cast<Connection*>(data)->addWorkspace(workspace); },
                        .done = [](void*, auto*) {},
                        .finished = [](void* data, auto*) { static_cast<Connection*>(data)->workspaceList = nullptr; },
                    };
                    ext_workspace_manager_v1_add_listener(self.workspaceList, &workspaces, &self);
                }
            },
            .global_remove = [](void* data, auto*, uint32_t id) {
                auto& self = *static_cast<Connection*>(data);
                if (auto output = self.outputs.find(id); output != self.outputs.end()) {
                    for (auto& [_, group] : self.groups)
                        group.outputs.erase(output->second.proxy);
                    if (output->second.logicalOutput)
                        zxdg_output_v1_destroy(output->second.logicalOutput);
                    wl_output_release(output->second.proxy);
                    self.outputs.erase(output);
                }
            },
        };
        wl_registry_add_listener(registry, &listener, this);
        if (wl_display_roundtrip(display) < 0 || wl_display_roundtrip(display) < 0)
            std::cerr << "hyprsharepicker: Wayland preview setup failed\n";
    }

    ~Connection() {
        if (!display)
            return;
        previews.clear();
        // This socket belongs exclusively to the preview subsystem. Disconnect
        // releases its server-side resources, including unfinished captures.
        for (const auto& [_, output] : outputs) {
            if (output.logicalOutput)
                zxdg_output_v1_destroy(output.logicalOutput);
            wl_output_destroy(output.proxy);
        }
        for (const auto& [handle, window] : windows) {
            if (window.mapping)
                wl_proxy_destroy(reinterpret_cast<wl_proxy*>(window.mapping));
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(handle));
        }
        for (const auto& [handle, _] : workspaces)
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(handle));
        for (const auto& [handle, _] : groups)
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(handle));
        for (auto* proxy : {reinterpret_cast<wl_proxy*>(registry), reinterpret_cast<wl_proxy*>(shm),
                            reinterpret_cast<wl_proxy*>(copy), reinterpret_cast<wl_proxy*>(outputSource),
                            reinterpret_cast<wl_proxy*>(toplevelSource), reinterpret_cast<wl_proxy*>(workspaceSource),
                            reinterpret_cast<wl_proxy*>(workspaceList), reinterpret_cast<wl_proxy*>(windowList),
                            reinterpret_cast<wl_proxy*>(mapping), reinterpret_cast<wl_proxy*>(outputManager)}) {
            if (proxy)
                wl_proxy_destroy(proxy);
        }
        wl_display_disconnect(display);
    }

    ext_image_capture_source_v1* source(const Source& choice) {
        if (!copy || !shm)
            return nullptr;
        if (choice.kind == Kind::Screen && outputSource) {
            for (const auto& [_, output] : outputs)
                if (output.name == choice.name)
                    return ext_output_image_capture_source_manager_v1_create_source(outputSource, output.proxy);
        }
        if (choice.kind == Kind::Window && toplevelSource && choice.address != 0) {
            for (const auto& [handle, window] : windows)
                if (window.address == choice.address)
                    return ext_foreign_toplevel_image_capture_source_manager_v1_create_source(toplevelSource, handle);
        }
        if (choice.kind == Kind::Workspace && workspaceSource) {
            ext_workspace_handle_v1* match = nullptr;
            for (const auto& [handle, name] : workspaces) {
                if (name != choice.name)
                    continue;
                if (!choice.outputs.empty() && !std::ranges::any_of(groups, [&](const auto& pair) {
                    const auto& group = pair.second;
                    return group.workspaces.contains(handle) && std::ranges::any_of(outputs, [&](const auto& pair) {
                        const auto& output = pair.second;
                        return group.outputs.contains(output.proxy) && std::ranges::find(choice.outputs, output.name) != choice.outputs.end();
                    });
                }))
                    continue;
                if (match)
                    return nullptr;
                match = handle;
            }
            if (match)
                return hyprland_workspace_image_capture_source_manager_v1_create_source(workspaceSource, match,
                    HYPRLAND_WORKSPACE_IMAGE_CAPTURE_SOURCE_MANAGER_V1_CAPTURE_MODE_EVERYTHING);
        }
        return nullptr;
    }
};

Capture::Capture() : connection(std::make_unique<Connection>()) {}
Capture::~Capture() = default;

int Capture::fd() const {
    return connection->display && !wl_display_get_error(connection->display) ? wl_display_get_fd(connection->display) : -1;
}

bool Capture::dispatch() {
    if (wl_display_dispatch(connection->display) < 0) {
        std::cerr << "hyprsharepicker: Wayland preview connection lost\n";
        for (auto& preview : connection->previews)
            preview->missing();
        return false;
    }
    return true;
}

void Capture::tick() {
    const auto now = Clock::now();
    const bool connected = fd() >= 0;
    for (auto& preview : connection->previews) {
        if (!preview->visible()) {
            if (preview->started) {
                preview->reset();
                preview->started.reset();
            }
            continue;
        }
        if (!preview->started)
            preview->started = now;
        if (connected && now >= preview->retryAt) {
            if (!preview->session) {
                if (auto* source = connection->source(preview->choice))
                    preview->start(connection->copy, source);
                else
                    preview->retryAt = now + 400ms;
            }
            if (preview->session)
                preview->request(connection->shm);
        }
        if (preview->lastImage.empty() && now - *preview->started > 2s)
            preview->missing();
    }
    if (connected)
        wl_display_flush(connection->display);
}

void Capture::clear() { connection->previews.clear(); }

void Capture::watch(const Source& source, ImageCallback callback, std::function<bool()> visible) {
    connection->previews.push_back(std::make_unique<Preview>(source, std::move(callback), std::move(visible)));
}

std::vector<Source> Capture::desktopSources() const {
    std::vector<Source> sources;
    for (const auto& [_, output] : connection->outputs)
        if (!output.name.empty())
            sources.push_back({Kind::Screen, output.name, output.description, "screen:" + output.name, 0, {}});
    for (const auto& [_, name] : connection->workspaces)
        if (!name.empty() && name.find_first_of("\r\n") == name.npos)
            sources.push_back({Kind::Workspace, name, {}, "workspace:" + name, 0, {}});
    return sources;
}

std::optional<MonitorGeometry> Capture::monitorGeometry(std::string_view name) const {
    for (const auto& [_, output] : connection->outputs)
        if (output.name == name && output.hasPosition && output.geometry.width > 0 && output.geometry.height > 0)
            return output.geometry;
    return std::nullopt;
}
}
