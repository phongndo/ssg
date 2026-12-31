-- ssg config: ~/.config/ssg/init.lua
--
-- App switching and window layouts, in place of yabai + skhd. ssg leaves
-- Spaces to macOS: for alt-1..0 to switch Desktops, set them in System
-- Settings > Keyboard > Keyboard Shortcuts > Mission Control > "Switch to
-- Desktop N".

-- Uncomment for a white outline on the focused window.
-- ssg.highlight(true)

-- Summon an app: bring it to the front with a window, or launch it. These
-- ship with macOS; add your own by bundle id, which a terminal will tell you:
--   osascript -e 'id of app "Slack"'
local apps = {
  f = "com.apple.finder",
  s = "com.apple.Safari",
  t = "com.apple.Terminal",
  m = "com.apple.MobileSMS",
  e = "com.apple.mail",
  n = "com.apple.Notes",
  c = "com.apple.iCal",
  r = "com.apple.reminders",
  p = "com.apple.Music",
  o = "com.apple.Photos",
}
for key, app in pairs(apps) do
  ssg.bind("alt-" .. key, "summon", { app = app })
end

-- Back to the app that was in front before this one.
ssg.bind("alt-q", "focus.previous")

-- A mark, in Lua: alt-shift-m remembers the front app, alt-' summons it.
-- Keys can run any Lua function; ssg.front(), ssg.apps() and ssg.summon()
-- are the pieces to build with.
local mark
ssg.bind("alt-shift-m", function() mark = ssg.front() end)
ssg.bind("alt-quote", function()
  if mark then ssg.summon(mark) end
end)

-- Window layouts, from ssg.tile, which ships inside ssg. Each Desktop has its
-- own layout:
--   stack   each window that opens fills the screen; one you drag or resize
--           goes back where it was when you let go, as with yabai
--   bsp     each window gets a tile: a new one splits a tile in two
-- In bsp, drop a window on another to swap them, and drag an edge to
-- resize. Windows already open when ssg starts stay where they are until
-- you press a key. Dialogs, panels and the apps listed in `float` are left
-- alone.
local tile = require("ssg.tile")
tile.setup {
  layout = "stack",  -- for each Desktop until you pick another
  gap = 10,
  -- drag_preview = false,  -- hide the white swap target while dragging
  float = { "com.apple.systempreferences" },
}

ssg.bind("alt-comma", function() tile.layout("stack") end)
ssg.bind("alt-slash", function() tile.layout("bsp") end)

-- In stack, snap the focused window to a half of the screen; in bsp, swap
-- it with the window on that side.
ssg.bind("alt-shift-h", function() tile.move("left") end)
ssg.bind("alt-shift-l", function() tile.move("right") end)
ssg.bind("alt-shift-k", function() tile.move("up") end)
ssg.bind("alt-shift-j", function() tile.move("down") end)

-- Focus the window to the left, below, above or to the right; in stack,
-- the previous or next window.
ssg.bind("alt-h", function() tile.focus("left") end)
ssg.bind("alt-j", function() tile.focus("down") end)
ssg.bind("alt-k", function() tile.focus("up") end)
ssg.bind("alt-l", function() tile.focus("right") end)

ssg.bind("alt-shift-f", function() tile.zoom() end)        -- fill the screen, again to put it back
ssg.bind("alt-shift-space", function() tile.float() end)   -- float, again to put it back
ssg.bind("alt-tab", function() tile.cycle(1) end)          -- next window on this Desktop
ssg.bind("alt-shift-tab", function() tile.cycle(-1) end)
ssg.bind("alt-shift-equal", function() tile.grow(0.05) end) -- a bigger share for this window
ssg.bind("alt-shift-minus", function() tile.grow(-0.05) end)
ssg.bind("alt-shift-b", function() tile.balance() end)     -- even out the splits

-- Optional BSP groups and layout history. Pick your own free chords.
-- ssg.bind("alt-g", function() tile.group("right") end)
-- ssg.bind("alt-shift-g", tile.ungroup)
-- ssg.bind("alt-shift-n", tile.next_in_group)
-- ssg.bind("alt-z", tile.undo)
-- ssg.bind("alt-shift-z", tile.redo)
-- ssg.bind("alt-period", function() tile.layout("scroll") end)
