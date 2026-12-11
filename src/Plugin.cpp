#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "reframework/API.hpp"
#include "sol/sol.hpp"
#include "utf8.h"

#include "Factories.hpp"
#include "d3d12/D3D12Renderer.hpp"
#include "draw/DrawList.hpp"

using API = reframework::API;
using Clock = std::chrono::high_resolution_clock;

struct Plugin {
    // Render thread only; the game thread reads has_renderer and surface_width/height.
    std::unique_ptr<D3D12Renderer> d3d12{};
    D2DPainter* d2d{};
    std::atomic<bool> has_renderer{};
    bool renderer_failed{}; // retried after a device reset
    std::atomic<int> surface_width{};
    std::atomic<int> surface_height{};
    std::atomic<int> hdr_mode{-1}; // -1: whatever the swap chain is in
    std::atomic<float> hdr_white{};
    // What the renderer last reported, kept here so scripts and the menu can read it from any thread.
    std::atomic<int> hdr_detected{-1};
    std::atomic<int> hdr_active{-1};
    std::atomic<int> hdr_format{}; // a DXGI_FORMAT
    std::atomic<float> hdr_white_nits{};
    std::vector<sol::protected_function> draw_fns{}; // under the Lua lock
    std::vector<sol::protected_function> init_fns{}; // under the Lua lock
    std::atomic<bool> has_draw_fns{};                // read by the render thread
    lua_State* lua{};
    std::atomic<bool> needs_init{};
    DrawList drawlist{};
    DrawList::Recorder recorder{}; // game thread, under the Lua lock
    DrawList::Recorder* cmds{};    // set while draw functions run
    Clock::time_point d2d_next_frame_time{Clock::now()};
    const std::chrono::duration<double> DEFAULT_UPDATE_INTERVAL{1.0 / 60.0};
    std::chrono::duration<double> d2d_update_interval{DEFAULT_UPDATE_INTERVAL};
    std::vector<DrawList::Command> painting{}; // render thread: what the mesh was built from
    std::vector<DrawList::Command> taken{};    // render thread: the update just taken
    std::mutex last_script_error_mutex{}; // set from both threads
    std::string last_script_error{};
};

Plugin* g_plugin{};

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_plugin = new Plugin{};
    }

    return TRUE;
}

void handle_error_message(const std::string& msg) {
    OutputDebugStringA(msg.c_str());

    std::scoped_lock _{g_plugin->last_script_error_mutex};
    g_plugin->last_script_error = msg;
}

std::string get_last_script_error() {
    std::scoped_lock _{g_plugin->last_script_error_mutex};
    return g_plugin->last_script_error;
}

// Only set inside a draw function.
DrawList::Recorder& commands() {
    if (g_plugin->cmds == nullptr) {
        throw std::runtime_error{"d2d drawing functions can only be called from a draw function passed to d2d.register"};
    }
    return *g_plugin->cmds;
}

// Font.new and Image.new return nil for a missing file.
template <typename T> std::shared_ptr<T> resource_arg(const sol::object& obj, const char* what) {
    std::shared_ptr<T> resource{};
    if (obj.is<T>()) {
        resource = obj.as<std::shared_ptr<T>>();
    }
    if (resource == nullptr) {
        throw std::runtime_error{std::string{"expected a d2d "} + what + ", got nil or another value"};
    }
    return resource;
}

const char* text_arg(const char* text) {
    if (text == nullptr) {
        throw std::runtime_error{"expected text, got nil"};
    }
    // Checked here so the calling script gets the error, not the render thread.
    const std::string_view view{text};
    if (!utf8::is_valid(view.begin(), view.end())) {
        throw std::runtime_error{"text is not valid UTF-8"};
    }
    return text;
}

auto get_d2d_max_updaterate() {
    return 1.0 / g_plugin->d2d_update_interval.count();
}
auto set_d2d_max_updaterate(double hz) {
    g_plugin->d2d_update_interval = std::chrono::duration<double>{1.0 / hz};
}

// -1 for auto, otherwise an HdrMode. Names rather than numbers, so scripts say what they mean.
int parse_hdr_mode(const char* name) {
    const std::string_view mode{name != nullptr ? name : ""};

    if (mode.empty() || mode == "auto") {
        return -1;
    }
    if (mode == "sdr") {
        return (int)HdrMode::Sdr;
    }
    if (mode == "scrgb") {
        return (int)HdrMode::Linear;
    }
    if (mode == "hdr10") {
        return (int)HdrMode::Hdr10;
    }

    throw std::runtime_error{"expected \"auto\", \"sdr\", \"scrgb\" or \"hdr10\""};
}

// Lua only sees images as small handles, so dropped ones could stay alive for hours. Collect when enough image
// memory or texture slots were used since the last collection, at most once per 5 of its own durations.
void collect_dropped_images(lua_State* l, int64_t new_bytes) {
    constexpr int64_t MIN_BUDGET = 64 * 1024 * 1024;
    constexpr int SLOT_LIMIT = D3D12Renderer::SRV_COUNT * 3 / 4;
    static int64_t created_bytes{};
    static int64_t held_bytes{}; // alive right after the last collection
    static Clock::time_point last_start{};
    static Clock::duration last_duration{};

    created_bytes += new_bytes;

    const auto budget = std::max(MIN_BUDGET, held_bytes);
    const auto over_budget = created_bytes >= budget || D2DImage::s_live_count >= SLOT_LIMIT;

    if (!over_budget || Clock::now() - last_start < last_duration * 5) {
        return;
    }

    last_start = Clock::now();
    lua_gc(l, LUA_GCCOLLECT);
    last_duration = Clock::now() - last_start;
    created_bytes = 0;
    held_bytes = D2DImage::s_live_bytes;
}

void on_ref_lua_state_created(lua_State* l) try {
    g_plugin->lua = l;
    sol::state_view lua{l};

    auto d2d = lua.create_table();
    auto detail = lua.create_table();

    std::string modpath{};
    modpath.resize(1024, 0);
    modpath.resize(GetModuleFileName(nullptr, modpath.data(), modpath.size()));

    d2d.new_usertype<D2DFont>(
        "Font", sol::meta_function::construct,
        [modpath](const char* firstparm, sol::object secondparm, sol::object thirdparm, sol::object fourthparm, sol::object fifthparm) {
            auto bold = false;
            auto italic = false;
            auto size = 24;
            std::string family;

            if (!secondparm.is<int>()) {
                family = secondparm.as<const char*>();

                size = thirdparm.as<int>();

                if (fourthparm.is<bool>()) {
                    bold = fourthparm.as<bool>();
                }

                if (fifthparm.is<bool>()) {
                    italic = fifthparm.as<bool>();
                }

                auto fonts_path = std::filesystem::path{modpath}.parent_path() / "reframework" / "fonts";
                auto font_path = fonts_path / firstparm;

                std::filesystem::create_directories(fonts_path);
                if (!std::filesystem::is_regular_file(font_path)) {
                    return std::shared_ptr<D2DFont>{nullptr};
                }

                return std::make_shared<D2DFont>(dwrite_factory(), font_path, family, size, bold, italic);
            } else {
                size = secondparm.as<int>();

                if (thirdparm.is<bool>()) {
                    bold = thirdparm.as<bool>();
                }

                if (fourthparm.is<bool>()) {
                    italic = fourthparm.as<bool>();
                }

                family = firstparm;
                if (family.find_first_of(".") != std::string::npos) {
                    auto fonts_path = std::filesystem::path{modpath}.parent_path() / "reframework" / "fonts";
                    auto font_path = fonts_path / family;

                    std::filesystem::create_directories(fonts_path);
                    if (!std::filesystem::is_regular_file(font_path)) {
                        return std::shared_ptr<D2DFont>{nullptr};
                    }

                    return std::make_shared<D2DFont>(dwrite_factory(), font_path, "", size, bold, italic);
                }

                return std::make_shared<D2DFont>(dwrite_factory(), firstparm, size, bold, italic);
            }
        },
        "measure", [](D2DFont& font, const char* text) { return font.measure(text_arg(text)); });

    d2d.new_usertype<D2DImage>(
        "Image", sol::meta_function::construct,
        [modpath](sol::this_state s, const char* filepath) {
            auto images_path = std::filesystem::path{modpath}.parent_path() / "reframework" / "images";
            auto image_path = images_path / filepath;

            std::filesystem::create_directories(images_path);
            if (!std::filesystem::is_regular_file(image_path)) {
                return std::shared_ptr<D2DImage>{nullptr};
            }

            auto image = std::make_shared<D2DImage>(wic_factory(), image_path);
            collect_dropped_images(s, image->bytes());
            return image;
        },
        "size", &D2DImage::size);

    detail["get_max_updaterate"] = []() { return get_d2d_max_updaterate(); };
    detail["set_max_updaterate"] = [](double fps) { set_d2d_max_updaterate(fps); };
    detail["get_last_error"] = []() { return get_last_script_error(); };
    detail["get_hdr"] = [](sol::this_state s) {
        sol::state_view lua{s};
        auto table = lua.create_table();

        const auto override_mode = g_plugin->hdr_mode.load();
        table["override"] = override_mode < 0 ? "auto" : hdr_mode_name(override_mode);

        // Whatever the render thread last saw; nothing here until the first frame has been drawn.
        const auto detected = g_plugin->hdr_detected.load();
        const auto active = g_plugin->hdr_active.load();

        if (active >= 0) {
            table["mode"] = hdr_mode_name(active);
            table["white_nits"] = g_plugin->hdr_white_nits.load();
        }

        if (detected >= 0) {
            table["detected"] = hdr_mode_name(detected);
            table["format"] = dxgi_format_name((DXGI_FORMAT)g_plugin->hdr_format.load());
        }

        return table;
    };
    // Stored for the render thread to hand to the renderer: it alone owns it.
    detail["set_hdr_mode"] = [](const char* mode) { g_plugin->hdr_mode = parse_hdr_mode(mode); };
    detail["set_hdr_white"] = [](float nits) { g_plugin->hdr_white = nits; };
    d2d["detail"] = detail;
    d2d["register"] = [](sol::protected_function init_fn, sol::protected_function draw_fn) {
        g_plugin->init_fns.emplace_back(init_fn);
        g_plugin->draw_fns.emplace_back(draw_fn);
        g_plugin->has_draw_fns = true;
        g_plugin->needs_init = true;
    };
    d2d["create_font"] = [](const char* name, int size, sol::object bold_obj, sol::object italic_obj) {
        auto bold = false;
        auto italic = false;

        if (bold_obj.is<bool>()) {
            bold = bold_obj.as<bool>();
        }

        if (italic_obj.is<bool>()) {
            italic = italic_obj.as<bool>();
        }

        return std::make_shared<D2DFont>(dwrite_factory(), name, size, bold, italic);
    };
    d2d["text"] = [](sol::object font_obj, const char* text, float x, float y, unsigned int color) {
        auto font = resource_arg<D2DFont>(font_obj, "font");
        commands().text(font, text_arg(text), x, y, color);
    };
    d2d["measure_text"] = [](sol::this_state s, sol::object font_obj, const char* text) {
        auto [w, h] = resource_arg<D2DFont>(font_obj, "font")->measure(text_arg(text));
        sol::variadic_results results{};
        results.push_back(sol::make_object(s, w));
        results.push_back(sol::make_object(s, h));
        return results;
    };
    d2d["fill_rect"] = [](float x, float y, float w, float h, unsigned int color) { commands().fill_rect(x, y, w, h, color); };
    d2d["filled_rect"] = d2d["fill_rect"];
    d2d["outline_rect"] = [](float x, float y, float w, float h, float thickness, unsigned int color) {
        commands().outline_rect(x, y, w, h, thickness, color);
    };
    d2d["rounded_rect"] = [](float x, float y, float w, float h, float rX, float rY, float thickness, unsigned int color) {
        commands().rounded_rect(x, y, w, h, rX, rY, thickness, color);
    };
    d2d["fill_rounded_rect"] = [](float x, float y, float w, float h, float rX, float rY, unsigned int color) {
        commands().fill_rounded_rect(x, y, w, h, rX, rY, color);
    };
    d2d["quad"] = [](float x1, float y1, float x2, float y2, float x3, float y3, float x4, float y4, float thickness, unsigned int color) {
        commands().quad(x1, y1, x2, y2, x3, y3, x4, y4, thickness, color);
    };
    d2d["fill_quad"] = [](float x1, float y1, float x2, float y2, float x3, float y3, float x4, float y4, unsigned int color) {
        commands().fill_quad(x1, y1, x2, y2, x3, y3, x4, y4, color);
    };
    d2d["line"] = [](float x1, float y1, float x2, float y2, float thickness, unsigned int color) {
        commands().line(x1, y1, x2, y2, thickness, color);
    };
	d2d["image"] = [](sol::object image_obj, float x, float y, sol::object w_obj, sol::object h_obj, sol::object alpha_obj) {
		auto image = resource_arg<D2DImage>(image_obj, "image");
		auto [w, h] = image->size();
		float alpha = 1.0f;

		if (w_obj.is<float>()) {
			w = w_obj.as<float>();
		}

		if (h_obj.is<float>()) {
			h = h_obj.as<float>();
		}

		if (alpha_obj.is<float>()) {
			alpha = alpha_obj.as<float>();
		}

		commands().image(image, x, y, w, h, alpha);
	};
    d2d["fill_circle"] = [](float x, float y, float r, unsigned int color) { commands().fill_circle(x, y, r, r, color); };
    d2d["circle"] = [](float x, float y, float r, float thickness, unsigned int color) {
        commands().circle(x, y, r, r, thickness, color);
    };
    d2d["fill_oval"] = [](float x, float y, float rX, float rY, unsigned int color) { commands().fill_circle(x, y, rX, rY, color); };
    d2d["oval"] = [](float x, float y, float rX, float rY, float thickness, unsigned int color) {
        commands().circle(x, y, rX, rY, thickness, color);
    };
    d2d["pie"] = [](float x, float y, float r, float startAngle, float sweepAngle, unsigned int color, sol::object clockwise_obj) {
        auto clockwise = true;

        if (clockwise_obj.is<bool>()) {
            clockwise = clockwise_obj.as<bool>();
        }
        commands().pie(x, y, r, startAngle, sweepAngle, color, clockwise);
    };
    d2d["outline_pie"] = [](float x, float y, float r, float startAngle, float sweepAngle, float thickness, unsigned int color,
                             sol::object clockwise_obj) {
        auto clockwise = true;

        if (clockwise_obj.is<bool>()) {
            clockwise = clockwise_obj.as<bool>();
        }
        commands().outline_pie(x, y, r, startAngle, sweepAngle, thickness, color, clockwise);
    };
    d2d["ring"] = [](float x, float y, float outerR, float innerR, float startAngle, float sweepAngle, unsigned int color,
                      sol::object clockwise_obj) {
        auto clockwise = true;

        if (clockwise_obj.is<bool>()) {
            clockwise = clockwise_obj.as<bool>();
        }
        commands().ring(x, y, outerR, innerR, startAngle, sweepAngle, color, clockwise);
    };
    d2d["outline_ring"] = [](float x, float y, float outerR, float innerR, float startAngle, float sweepAngle, float thickness,
                              unsigned int color,
                      sol::object clockwise_obj) {
        auto clockwise = true;

        if (clockwise_obj.is<bool>()) {
            clockwise = clockwise_obj.as<bool>();
        }
        commands().outline_ring(x, y, outerR, innerR, startAngle, sweepAngle, thickness, color, clockwise);
    };
    d2d["surface_size"] = [](sol::this_state s) {
        sol::variadic_results results{};
        results.push_back(sol::make_object(s, g_plugin->surface_width.load()));
        results.push_back(sol::make_object(s, g_plugin->surface_height.load()));
        return results;
    };
    lua["d2d"] = d2d;
    g_plugin->needs_init = true;
} catch (const std::exception& e) {
    handle_error_message(e.what());
    API::get()->log_error("[reframework-d2d] [on_ref_lua_state_created] %s", e.what());
}

void on_ref_lua_state_destroyed(lua_State* l) try {
    g_plugin->drawlist.clear();
    g_plugin->recorder.commands.clear();
    g_plugin->has_draw_fns = false;
    g_plugin->draw_fns.clear();
    g_plugin->init_fns.clear();
    {
        std::scoped_lock _{g_plugin->last_script_error_mutex};
        g_plugin->last_script_error.clear();
    }
    g_plugin->lua = nullptr;
} catch (const std::exception& e) {
    handle_error_message(e.what());
    API::get()->log_error("[reframework-d2d] [on_ref_lua_state_destroyed] %s", e.what());
}

// The renderer, and what it was built for. The next frame makes a new one if scripts are drawing.
void release_renderer() {
    g_plugin->has_renderer = false;
    g_plugin->drawlist.clear();
    g_plugin->d2d = nullptr;
    g_plugin->d3d12.reset();
}

void on_ref_device_reset() try {
    release_renderer();
    g_plugin->renderer_failed = false;
} catch (const std::exception& e) {
    handle_error_message(e.what());
    API::get()->log_error("[reframework-d2d] [on_ref_lua_device_reset] %s", e.what());
}

void on_ref_frame() try {
    if (!g_plugin->has_draw_fns) {
        // Lua reset: release the old scripts' fonts and images.
        g_plugin->painting.clear();
        g_plugin->taken.clear();
        return;
    }

    auto renderer_data = API::get()->param()->renderer_data;

    if (renderer_data == nullptr) {
        return;
    }

    // The game can replace its swap chain, when HDR or the display mode changes for one: all of this is bound to it.
    if (g_plugin->d3d12 != nullptr && !g_plugin->d3d12->target_matches((IDXGISwapChain*)renderer_data->swapchain)) {
        release_renderer();
    }

    if (g_plugin->d3d12 == nullptr) {
        if (g_plugin->renderer_failed) {
            return;
        }

        try {
            g_plugin->d3d12 = std::make_unique<D3D12Renderer>((IDXGISwapChain*)renderer_data->swapchain,
                (ID3D12Device*)renderer_data->device, (ID3D12CommandQueue*)renderer_data->command_queue);
        } catch (const std::exception& e) {
            g_plugin->renderer_failed = true;
            handle_error_message(e.what());
            API::get()->log_error("[reframework-d2d] Renderer setup failed, not retrying until the device resets: %s", e.what());
            return;
        }
        g_plugin->d2d = g_plugin->d3d12->get_d2d().get();
        g_plugin->painting.clear(); // the new renderer has no mesh yet

        auto [w, h] = g_plugin->d2d->surface_size();
        g_plugin->surface_width = w;
        g_plugin->surface_height = h;
        g_plugin->needs_init = true;
        g_plugin->has_renderer = true;
    }

    // Scripts and the menu set these from any thread; the renderer is this thread's to touch.
    g_plugin->d3d12->set_hdr_mode(g_plugin->hdr_mode);
    g_plugin->d3d12->set_hdr_white(g_plugin->hdr_white);

    const auto hdr = g_plugin->d3d12->hdr_info();
    g_plugin->hdr_detected = hdr.detected;
    g_plugin->hdr_active = hdr.mode;
    g_plugin->hdr_format = (int)hdr.format;
    g_plugin->hdr_white_nits = hdr.white_nits;

    // Just return if we need init since its not ready yet.
    if (g_plugin->needs_init) {
        return;
    }

    // Most updates of a HUD draw what the last one drew: those keep the mesh built from it.
    const bool update_d2d = g_plugin->drawlist.take(g_plugin->taken) && g_plugin->taken != g_plugin->painting;
    if (update_d2d) {
        std::swap(g_plugin->painting, g_plugin->taken);
    }

    g_plugin->d3d12->render(
        [](D2DPainter& d2d) {
            for (auto&& cmd : g_plugin->painting) {
                switch (cmd.type) {
                case DrawList::CommandType::TEXT:
                    g_plugin->d2d->text(cmd.font_resource, cmd.str, cmd.text.x, cmd.text.y, cmd.text.color);
                    break;

                case DrawList::CommandType::FILL_RECT:
                    g_plugin->d2d->fill_rect(cmd.fill_rect.x, cmd.fill_rect.y, cmd.fill_rect.w, cmd.fill_rect.h, cmd.fill_rect.color);
                    break;

                case DrawList::CommandType::OUTLINE_RECT:
                    g_plugin->d2d->outline_rect(cmd.outline_rect.x, cmd.outline_rect.y, cmd.outline_rect.w, cmd.outline_rect.h,
                        cmd.outline_rect.thickness, cmd.outline_rect.color);
                    break;

                case DrawList::CommandType::ROUNDED_RECT:
                    g_plugin->d2d->rounded_rect(cmd.rounded_rect.x, cmd.rounded_rect.y, cmd.rounded_rect.w, cmd.rounded_rect.h,
                        cmd.rounded_rect.rX, cmd.rounded_rect.rY, cmd.rounded_rect.thickness, cmd.rounded_rect.color);
                    break;

                case DrawList::CommandType::FILL_ROUNDED_RECT:
                    g_plugin->d2d->fill_rounded_rect(cmd.rounded_rect.x, cmd.rounded_rect.y, cmd.rounded_rect.w, cmd.rounded_rect.h,
                        cmd.rounded_rect.rX, cmd.rounded_rect.rY, cmd.rounded_rect.color);
                    break;

                case DrawList::CommandType::QUAD:
                    g_plugin->d2d->quad(cmd.quad.x1, cmd.quad.y1, cmd.quad.x2, cmd.quad.y2, cmd.quad.x3, cmd.quad.y3, 
                        cmd.quad.x4, cmd.quad.y4, cmd.quad.thickness, cmd.quad.color);
                    break;

                case DrawList::CommandType::FILL_QUAD:
                    g_plugin->d2d->fill_quad(cmd.fill_quad.x1, cmd.fill_quad.y1, cmd.fill_quad.x2, cmd.fill_quad.y2, 
                        cmd.fill_quad.x3, cmd.fill_quad.y3, cmd.fill_quad.x4, cmd.fill_quad.y4, cmd.fill_quad.color);
                    break;

                case DrawList::CommandType::LINE:
                    g_plugin->d2d->line(cmd.line.x1, cmd.line.y1, cmd.line.x2, cmd.line.y2, cmd.line.thickness, cmd.line.color);
                    break;

                case DrawList::CommandType::IMAGE:
                    g_plugin->d2d->image(cmd.image_resource, cmd.image.x, cmd.image.y, cmd.image.w, cmd.image.h, cmd.image.alpha);
                    break;

                case DrawList::CommandType::FILL_CIRCLE:
                    g_plugin->d2d->fill_circle(
                        cmd.fill_circle.x, cmd.fill_circle.y, cmd.fill_circle.radiusX, cmd.fill_circle.radiusY, cmd.fill_circle.color);
                    break;

                case DrawList::CommandType::CIRCLE:
                    g_plugin->d2d->circle(cmd.circle.x, cmd.circle.y, cmd.circle.radiusX, cmd.circle.radiusY, cmd.circle.thickness, cmd.circle.color);
                    break;

                case DrawList::CommandType::PIE:
                    g_plugin->d2d->pie(cmd.pie.x, cmd.pie.y, cmd.pie.r, cmd.pie.startAngle, cmd.pie.sweepAngle, 0, cmd.pie.color, cmd.pie.clockwise);
                    break;

                case DrawList::CommandType::OUTLINE_PIE:
                    g_plugin->d2d->pie(cmd.outline_pie.x, cmd.outline_pie.y, cmd.outline_pie.r, cmd.outline_pie.startAngle,
                        cmd.outline_pie.sweepAngle, cmd.outline_pie.thickness, cmd.outline_pie.color, cmd.outline_pie.clockwise);
                    break;

                case DrawList::CommandType::RING:
                    g_plugin->d2d->ring(cmd.ring.x, cmd.ring.y, cmd.ring.outerRadius, cmd.ring.innerRadius, cmd.ring.startAngle, cmd.ring.sweepAngle,
                        0, cmd.ring.color, cmd.ring.clockwise);
                    break;

                case DrawList::CommandType::OUTLINE_RING:
                    g_plugin->d2d->ring(cmd.outline_ring.x, cmd.outline_ring.y, cmd.outline_ring.outerRadius, cmd.outline_ring.innerRadius,
                        cmd.outline_ring.startAngle, cmd.outline_ring.sweepAngle, cmd.outline_ring.thickness, cmd.outline_ring.color, cmd.outline_ring.clockwise);
                    break;
                }
            }
        },
        update_d2d);
} catch (const std::exception& e) {
    // The mesh may not match what was taken: build it again even if the next update draws the same.
    g_plugin->painting.clear();
    handle_error_message(e.what());
    // g_plugin->ref->functions->log_plugin->error(e.what());
}

void on_begin_rendering() try {
    if (!g_plugin->has_renderer) {
        return;
    }

    // Cleared first, so a renderer recreated meanwhile asks again.
    if (g_plugin->needs_init.exchange(false)) {
        auto _ = API::LuaLock{};

        for (const auto& init_fn : g_plugin->init_fns) {
            try {
                auto result = init_fn();

                if (!result.valid()) {
                    sol::script_throw_on_error(g_plugin->lua, std::move(result));
                }
            } catch (const std::exception& e) {
                // Not a MessageBox: it blocks with the Lua lock held and can open behind the game.
                handle_error_message(e.what());
                API::get()->log_error("[reframework-d2d] [init_fn] %s", e.what());
            }
        }
    }

    auto now = Clock::now();

    if (now >= g_plugin->d2d_next_frame_time) {
        auto lua_lock = API::LuaLock{};
        g_plugin->recorder.commands.clear();
        g_plugin->cmds = &g_plugin->recorder;

        for (const auto& draw_fn : g_plugin->draw_fns) {
            try {
                auto result = draw_fn();

                if (!result.valid()) {
                    sol::script_throw_on_error(g_plugin->lua, std::move(result));
                }
            } catch (const std::exception& e) {
                handle_error_message(e.what());
            }
        }

        g_plugin->cmds = nullptr;
        g_plugin->drawlist.publish(g_plugin->recorder);
        // From the deadline, not from now, or every update runs late by part of a frame. More than an interval behind
        // (a hitch): start over from now.
        const auto interval = std::chrono::duration_cast<Clock::duration>(g_plugin->d2d_update_interval);
        g_plugin->d2d_next_frame_time += interval;
        if (g_plugin->d2d_next_frame_time <= now) {
            g_plugin->d2d_next_frame_time = now + interval;
        }
    }
} catch (const std::exception& e) {
    handle_error_message(e.what());
    // g_plugin->ref->functions->log_error(e.what());
}

extern "C" __declspec(dllexport) void reframework_plugin_required_version(REFrameworkPluginVersion* version) {
    version->major = REFRAMEWORK_PLUGIN_VERSION_MAJOR;
    version->minor = REFRAMEWORK_PLUGIN_VERSION_MINOR;
    version->patch = REFRAMEWORK_PLUGIN_VERSION_PATCH;
}

extern "C" __declspec(dllexport) bool reframework_plugin_initialize(const REFrameworkPluginInitializeParam* param) {
    if (param->renderer_data->renderer_type != REFRAMEWORK_RENDERER_D3D12) {
        return false;
    }

    reframework::API::initialize(param);

    param->functions->on_lua_state_created(on_ref_lua_state_created);
    param->functions->on_lua_state_destroyed(on_ref_lua_state_destroyed);
    param->functions->on_present(on_ref_frame);
    param->functions->on_device_reset(on_ref_device_reset);
    param->functions->on_pre_application_entry("BeginRendering", on_begin_rendering);

    return true;
}
