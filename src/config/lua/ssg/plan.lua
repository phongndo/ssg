-- An arrangement holds only values from the callback snapshot. The reducer
-- checks every target before issuing the first platform request.
local methods = {}
local function reference(window)
  if type(window) == "table" then return { id = window.id, generation = window.generation } end
  return { id = window }
end

function methods:frame(window, rect)
  local row = reference(window)
  row.x, row.y, row.w, row.h = rect.x, rect.y, rect.w, rect.h
  self.frames = self.frames or {}
  self.frames[#self.frames + 1] = row
  return self
end

function methods:focus(window)
  self.focus_target = reference(window)
  return self
end

function methods:apply()
  ssg.run("apply", { frames = self.frames, focus = self.focus_target, revision = self.revision })
end

---@return ssg.Plan
function ssg.plan()
  return setmetatable({ revision = ssg.revision() }, { __index = methods })
end
