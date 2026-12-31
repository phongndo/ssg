-- Retained Lua heap after the same edits with and without undo. Only the
-- benchmark forces collection, outside the timed work.
local tile = require("ssg.tile")
tile.setup { layout = "bsp", gap = 4, history = tonumber(ssg.store("depth")) }
ssg.bind("alt-1", function() tile.layout("bsp") end)
-- Unequal increments give each saved split a distinct ratio.
ssg.bind("alt-2", function() tile.grow(0.025) end)
ssg.bind("alt-3", function() tile.grow(-0.02) end)
ssg.bind("alt-4", function()
  collectgarbage("collect")
  collectgarbage("collect")
  ssg.run("store.set", { key = "heap", value = tostring(math.floor(collectgarbage("count") * 1024)) })
end)
