-- Some mods check for d2d with require("reframework-d2d"), which runs this file a second time.
if _G.reframework_d2d_settings_loaded then return end
_G.reframework_d2d_settings_loaded = true

local cfg = json.load_file("reframework-d2d.json")

re.on_config_save(
    function()
        json.dump_file("reframework-d2d.json", cfg)
    end
)

re.on_draw_ui(
    function()
        if not imgui.collapsing_header("REFramework D2D (D3D12)") then return end

        local changed, value = imgui.slider_int("Max Update Rate", cfg.max_update_rate, 1, 300)
        if changed then 
            cfg.max_update_rate = value 
        end

        local hdr = d2d.detail.get_hdr()

        if imgui.collapsing_header("HDR") then
            imgui.text("Back buffer: " .. (hdr.format or "not known yet"))

            local drawn_as = hdr.mode or "not known yet"
            if hdr.detected ~= nil and hdr.detected ~= hdr.mode then
                drawn_as = drawn_as .. " (" .. hdr.detected .. " detected)"
            end
            imgui.text("Drawing as: " .. drawn_as)

            -- What a script's 0xFFFFFFFF is worth: 203 nits in HDR10 is BT.2408's graphics white, and 80 is
            -- scRGB's own white. Tune it until the overlay matches the game's own UI.
            local changed_white, white = imgui.slider_float("White (nits)", cfg.hdr_white or hdr.white_nits or 203, 40, 1000)
            if changed_white then
                cfg.hdr_white = white
                d2d.detail.set_hdr_white(white)
            end

            local changed_mode, mode = imgui.combo("Color space", cfg.hdr_mode or "auto", {
                auto = "Auto",
                sdr = "SDR (sRGB)",
                scrgb = "scRGB (linear)",
                hdr10 = "HDR10 (PQ, BT.2020)"
            })
            if changed_mode then
                cfg.hdr_mode = mode
                d2d.detail.set_hdr_mode(mode)
            end
        end

        local last_error = d2d.detail.get_last_error()
        if last_error ~= "" then
            imgui.text("Last Script Error:")
            imgui.text_colored(last_error, 0xFF0000FF)
        end
    end
)

d2d.register(
    function()
        if not cfg then
            cfg = {
                max_update_rate = d2d.detail.get_max_updaterate() 
            }
        end

        -- The renderer is new here, so it starts over: hand it the HDR settings saved last time.
        if cfg.hdr_mode then
            d2d.detail.set_hdr_mode(cfg.hdr_mode)
        end

        if cfg.hdr_white then
            d2d.detail.set_hdr_white(cfg.hdr_white)
        end
    end,
    function()
        d2d.detail.set_max_updaterate(cfg.max_update_rate)
    end
)
