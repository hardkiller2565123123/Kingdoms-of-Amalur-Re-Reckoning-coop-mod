#pragma once

// Executed by the game's own HavokScript VM after the original main_menu
// module finishes loading. Native button_tree owns layout, focus and input.
inline constexpr char kMultiplayerMenuScript[] = R"AmalurLua(
local install_labels = function() end
local installed, install_error = pcall(function()
local menu = _G.main_menu
assert(menu, "main_menu module unavailable")
if menu and not menu.amalur_coop_installed then
    local original_info = menu.get_button_tree_info
    local original_update = menu.on_update_event
    local multiplayer_id = 0x414301
    local host_id = 0x414302
    local join_id = 0x414303
    local status_id = 0x414304
    local status = "Choose Host or Join to select your save."
    local ticks = 0
    local save_pending = false
    local function choose_save()
        -- Select the existing Load Game node through native navigation. This
        -- preserves save-device checks, lazy window loading and Back behavior.
        local tree = menu.m_button_tree
        local load = tree and tree:find_node(735424)
        assert(load and not load.disabled, "Load Game is unavailable")
        -- launch_into hides windows but skips normal close/exit callbacks.
        -- Unwind through native Back navigation so module focus is released.
        local depth = 0
        while not tree:is_root() and depth < 8 do
            tree:go_up_a_level()
            depth = depth + 1
        end
        assert(tree:is_root(), "Could not return to the main menu")
        tree:set_highlight(tree.m_lookup_table[735424].index)
        tree:go_down_a_level()
    end
    local function refresh_status(text)
        status = text or status
        if menu.m_button_tree then
            menu.m_button_tree:change_button_title(status_id, status)
        end
    end
    local function host()
        if save_pending then return end
        refresh_status(print("__AmalurCoop:host"))
        save_pending = true
    end
    local function join()
        if save_pending then return end
        refresh_status(print("__AmalurCoop:join"))
        save_pending = true
    end
    -- Module children go through build_tree, which supplies parent/root links
    -- and controller navigation metadata for every Host/Join leaf.
    -- loadstring inherits the main_menu module environment in this VM.
    -- button_tree resolves module names in _G, not in main_menu's fields.
    _G.amalur_coop_menu = { button_tree_callback = function() end }
    _G.amalur_coop_menu.get_button_tree_info = function()
        return {
            id_string = multiplayer_id,
            title = "Multiplayer",
            description = "Choose a session and the character save you want to play.",
            extra_wins = {},
            children = {
                { id_string = host_id, title = "Host", override = host,
                  description = "Host a co-op session on the configured port.", children = {} },
                { id_string = join_id, title = "Join", override = join,
                  description = "Join the configured address, or discover a LAN host automatically.", children = {} },
                { id_string = status_id, title = status, disabled = true, children = {} }
            }
        }
    end
    menu.get_button_tree_info = function(...)
        local root = original_info(...)
        root.children = root.children or {}
        local at = #root.children + 1
        for index, child in ipairs(root.children) do
            if child.module == "options_win" then at = index; break end
        end
        table.insert(root.children, at, { module = "amalur_coop_menu" })
        return root
    end
    menu.on_update_event = function(...)
        if original_update then original_update(...) end
        install_labels()
        if save_pending then
            save_pending = false
            local ok, err = pcall(choose_save)
            if not ok then
                refresh_status("Could not open Load Game. Use Back and select Load Game.")
                print("__AmalurCoop:error:Load Game: " .. string.sub(tostring(err), 1, 350))
            end
        end
        ticks = ticks + 1
        if ticks >= 60 then
            ticks = 0
            local next_status = print("__AmalurCoop:status")
            if next_status and next_status ~= status then refresh_status(next_status) end
        end
    end
    menu.amalur_coop_installed = true
    print("__AmalurCoop:ready")
end
end)
if not installed then print("__AmalurCoop:error:" .. string.sub(tostring(install_error), 1, 450)) end

-- Reuse the native target-window art and projection, with independent ownership.
-- Names arrive as hex data, never executable Lua or format strings.
install_labels = function()
    -- Never require gameplay UI from main_menu. player_hud_bars itself imports
    -- InGameUIStartup and initializes module state; the game owns that order.
    local hud = rawget(_G, "player_hud_bars")
    local target = rawget(_G, "target_win")
    local layers = rawget(_G, "ui_layers_win")
    if not hud or not target or not layers or not hud.m_inited or
        type(hud.on_update_event) ~= "function" or
        type(target.on_update_event) ~= "function" or
        type(layers.get_layer) ~= "function" then return end
    if hud.amalur_coop_labels then return end
local hud_ok, hud_error = pcall(function()
    local plates, owned = {}, {}
    local errors = 0
    local disabled = false
    local function remove(id)
        local p = plates[id]
        if p then
            pcall(WINDOW.destroy_window, p.win)
            owned[p.win] = nil
            plates[id] = nil
        end
    end
    local target_update = _G.target_win.on_update_event
    _G.target_win.on_update_event = function(win, ...)
        if owned[win] then return end
        return target_update(win, ...)
    end
    local function find(win, id)
        return WINDOW.find_window(win, id, -1, true)
    end
    local function make(id)
        -- The second argument selects the root in the UI asset, not a unique
        -- instance name. Match the native target manager's TARGET_WIN root.
        local win = WINDOW.create_window(UIXML_ID("target_win"), "TARGET_WIN",
            _G.ui_layers_win.get_layer(1587739))
        assert(win, "could not create multiplayer nameplate")
        local p = { win = win }
        plates[id], owned[win] = p, true
        p.health = find(win, 12616982)
        p.left, p.right = find(win, 6749201), find(win, 8078322)
        p.label = WINDOW.find_static_type(win, 1221325, 20966042, -1, true)
        assert(p.health and p.left and p.right and p.label, "multiplayer nameplate components unavailable")
        local level = WINDOW.find_static_type(win, 1221325, 5529537, -1, true)
        if level then WINDOW.set_visible(level, false) end
        for _, child in ipairs({6926958,12530213,3288245,1487936,15967582,18317438,
            26918005,25032099,15353914,15373073,21269335,30327206,7033804}) do
            local item = find(win, child)
            if item then WINDOW.set_visible(item, false) end
        end
        WINDOW.set_visible(p.label, true)
        return p
    end
    local function update()
        local data = print("__AmalurCoop:labels") or ""
        if data == "!" then return end -- transient bridge contention
        if data == "" then
            local stale = {}; for id in pairs(plates) do table.insert(stale,id) end
            for _, id in ipairs(stale) do remove(id) end
            return -- no gameplay name lookup or native UI work without peers
        end
        local player = get_player()
        if player and ACTOR.is_valid(player) then
            local name = PLAYER.get_player_name()
            if type(name) == "string" and #name > 0 and #name < 96 then
                print("__AmalurCoop:name:" .. name)
            end
        end
        local seen = {}
        for id, x, y, z, hp, maximum, encoded in string.gmatch(data,
            "(%d+)|([^|]+)|([^|]+)|([^|]+)|(%d+)|(%d+)|([%x]+)\n") do
            x, y, z, hp, maximum = tonumber(x), tonumber(y), tonumber(z), tonumber(hp), tonumber(maximum)
            if x and y and z and hp and maximum then
                seen[id] = true
                local sx, sy = WINDOW.world_to_screen(x, y, z)
                local visible = sx and sy and sx >= 0 and sy >= 0 and
                    sx < WINDOW.get_screen_width() and sy < WINDOW.get_screen_height()
                local p = plates[id]
                if visible then
                    p = p or make(id)
                    local name = string.gsub(encoded, "%x%x", function(pair) return string.char(tonumber(pair,16)) end)
                    if name ~= p.name then
                        WINDOW.set_label_text(p.label, name)
                        p.name = name
                    end
                    WINDOW.set_visible(p.health, maximum > 0)
                    local percent = maximum > 0 and math.max(0, math.min(100, hp * 100 / maximum)) or 0
                    WINDOW.set_percent_filled(p.left, percent)
                    WINDOW.set_percent_filled(p.right, percent)
                    WINDOW.move(p.win, sx - WINDOW.get_width(p.win) / 2, sy)
                    WINDOW.set_visible(p.win, true)
                elseif p then WINDOW.set_visible(p.win, false) end
            end
        end
        local stale = {}
        for id in pairs(plates) do if not seen[id] then table.insert(stale,id) end end
        for _, id in ipairs(stale) do remove(id) end
    end
    local original = hud.on_update_event
    hud.on_update_event = function(...)
        if original then original(...) end
        if disabled then return end
        local ok, err = pcall(update)
        if not ok then
            local ids = {}; for id in pairs(plates) do table.insert(ids,id) end
            for _, id in ipairs(ids) do remove(id) end
            if errors < 3 then print("__AmalurCoop:error:Nameplates: " .. string.sub(tostring(err),1,400)) end
            errors = errors + 1
            -- Do not create/destroy a failing native window on every HUD tick.
            -- Keep the original HUD running; reset on the next game launch.
            disabled = true
        end
    end
    hud.amalur_coop_labels = true
end)
if not hud_ok then print("__AmalurCoop:error:Nameplates install: " .. string.sub(tostring(hud_error),1,400)) end
end
_G.amalur_coop_install_labels = install_labels
install_labels()
)AmalurLua";

// Runs only after the game's original HUD module has loaded naturally.
inline constexpr char kMultiplayerHudScript[] = R"AmalurHud(
local hud = rawget(_G, "player_hud_bars")
if hud and not hud.amalur_coop_bootstrap and type(hud.on_update_event) == "function" then
    local original = hud.on_update_event
    hud.on_update_event = function(...)
        original(...)
        if not hud.amalur_coop_labels then
            local install = rawget(_G, "amalur_coop_install_labels")
            if install then install() end
        end
    end
    hud.amalur_coop_bootstrap = true
end
)AmalurHud";
