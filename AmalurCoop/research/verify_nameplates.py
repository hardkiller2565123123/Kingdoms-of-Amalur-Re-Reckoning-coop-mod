"""Exercise the embedded Lua HUD with UI/network services mocked (not live UI)."""
from pathlib import Path
from lupa.lua51 import LuaRuntime

source = (Path(__file__).parents[1] / 'src/menu/MainMenuScript.h').read_text()
source = source.split('-- Reuse the native target-window art', 1)[1].split(')AmalurLua";', 1)[0]
source = '-- Reuse the native target-window art' + source
lua = LuaRuntime(unpack_returned_tuples=True)
lua.execute(r'''
errors, labels, names, windows = {}, '', {}, {}
created, destroyed, originalUpdates, targetUpdates = 0,0,0,0
function require(name) if name == 'target_win' then return end error('nameplates must not load gameplay modules: ' .. name) end
function print(s)
    if s == '__AmalurCoop:labels' then return labels end
    if string.sub(s,1,18) == '__AmalurCoop:name:' then table.insert(names,string.sub(s,19)); return end
    table.insert(errors,s)
end
function get_player() return 1 end
ACTOR = { is_valid = function() return true end }
PLAYER = { get_player_name = function() return 'Local Hero' end }
function UIXML_ID(s) assert(s=='target_win'); return 99 end
player_hud_bars = { m_inited = true, on_update_event = function() originalUpdates=originalUpdates+1 end }
target_win_manager = {}
target_win = { on_update_event = function() targetUpdates=targetUpdates+1 end }
ui_layers_win = { get_layer = function(id) assert(id==1587739);return 7 end }
WINDOW = {}
function WINDOW.create_window(asset,name,layer)
    assert(asset==99 and layer==7 and name=='TARGET_WIN');created=created+1
    local w={name=name,children={},visible=false}; windows[name]=w;return w
end
function WINDOW.find_window(w,id) w.children[id]=w.children[id] or {};return w.children[id] end
function WINDOW.find_static_type(w,t,id) assert(t==1221325);return WINDOW.find_window(w,id) end
function WINDOW.set_visible(w,v) w.visible=v end
function WINDOW.set_label_text(w,s) w.text=s end
function WINDOW.set_percent_filled(w,v) assert(v>=0 and v<=100);w.percent=v end
function WINDOW.move(w,x,y) w.x=x;w.y=y end
function WINDOW.get_width(w) return 120 end
function WINDOW.get_screen_width() return 1920 end
function WINDOW.get_screen_height() return 1080 end
function WINDOW.world_to_screen(x,y,z) if z<0 then return nil,nil end;return x,y end
function WINDOW.destroy_window(w) assert(not w.destroyed); w.destroyed=true; destroyed=destroyed+1 end
''')
g = lua.globals()
lua.execute('saved_hud_update = player_hud_bars.on_update_event; saved_target_update = target_win.on_update_event; player_hud_bars.m_inited=false')
lua.execute(source)
lua.execute('assert(not player_hud_bars.amalur_coop_labels and player_hud_bars.on_update_event == saved_hud_update and target_win.on_update_event == saved_target_update)')
bootstrap = (Path(__file__).parents[1] / 'src/menu/MainMenuScript.h').read_text().split('R"AmalurHud(',1)[1].split(')AmalurHud"',1)[0]
lua.execute(bootstrap)
g.player_hud_bars.on_update_event(1,16)
assert g.created == 0 and not g.player_hud_bars.amalur_coop_labels
g.player_hud_bars.m_inited = True
# Main menu receives no further events: only the natural HUD tick can install.
g.player_hud_bars.on_update_event(1,16)
assert g.player_hud_bars.amalur_coop_labels
lua.execute('installed_update=player_hud_bars.on_update_event')
g.install_labels()
lua.execute(bootstrap)
lua.execute('assert(installed_update == player_hud_bars.on_update_event); originalUpdates=0')
print('PASS deferred HUD installation without any main menu ticks; no forced require; installs once after native initialization')

def frame(data):
    g.labels = data
    g.player_hud_bars.on_update_event(1, 16)
    assert len(g.errors) == 0, list(g.errors.values())

name = 'Éowyn " ] ]; error("injection") --'
row = f'2|400|300|225|30|100|{name.encode().hex()}\n'
frame(row)
w = g.windows['TARGET_WIN']
assert w.children[20966042].text == name
assert w.children[6749201].percent == 30 and w.visible
assert w.x == 340 and w.y == 300
g.target_win.on_update_event(w, 16)
assert g.targetUpdates == 0
g.target_win.on_update_event('normal NPC window', 16)
assert g.targetUpdates == 1
for _ in range(100): frame(row)
assert g.created == 1 and g.originalUpdates == 101
assert g.names[1] == 'Local Hero'
frame('!'); assert w.visible and not w.destroyed
frame(row.replace('|225|', '|-1|')); assert not w.visible
frame(row.replace('|30|100|', '|0|100|')); assert w.children[6749201].percent == 0
frame(row.replace('|30|100|', '|0|0|')); assert not w.children[12616982].visible
frame(''); assert w.destroyed and g.destroyed == 1
frame(row); assert g.created == 2
frame('bad row'); assert g.destroyed == 2
print('PASS Lua nameplates: native UI calls, literal UTF-8 names, health changes, stable updates, offscreen hiding, contention, disconnect and rejoin; services mocked')
lua.execute('''
function WINDOW.find_window() error('simulated missing native child') end
''')
g.labels = row
g.player_hud_bars.on_update_event(1, 16)
assert len(g.errors) == 1
before, updates = g.created, g.originalUpdates
for _ in range(100): g.player_hud_bars.on_update_event(1, 16)
assert g.created == before and g.originalUpdates == updates + 100
assert g.destroyed == g.created
print('PASS failed nameplate cleans up once, stops retrying and preserves original HUD updates')
