-- The recipes sqedit ships: refactors of C++ sources (sqedit recipe NAME ...,
-- or Code's :SqRefactor). A workspace's refactors.lua, or the person's in
-- ~/.config/sqide, may define a recipe of the same name in its place.

local cxx = { "**/*.cppm", "**/*.ixx", "**/*.mpp", "**/*.cpp", "**/*.cc", "**/*.cxx",
              "**/*.c", "**/*.h", "**/*.hpp", "**/*.hh", "**/*.inl" }

local function sources() return files(table.unpack(cxx)) end

-- Text put in a replacement as itself ({ } and \ are a replacement's own).
local function as_is(text)
  return (text:gsub("[{}\\]", { ["{"] = "{{", ["}"] = "}}", ["\\"] = "\\\\" }))
end

local function trimmed(line) return line:match("^%s*(.-)%s*$") end

local function lines(text)
  local out = {}
  for line in (text .. "\n"):gmatch("([^\n]*)\n") do out[#out + 1] = line end
  if text:sub(-1) == "\n" then out[#out] = nil end
  return out
end

-- Paths: the workspace's, with '/' between their parts.
local function dir_of(path) return path:match("^(.*)/[^/]*$") or "" end
local function join(dir, path) if dir == "" then return path end return dir .. "/" .. path end
local function normal(path)
  local parts = {}
  for part in path:gmatch("[^/]+") do
    if part == ".." and #parts > 0 and parts[#parts] ~= ".." then
      table.remove(parts)
    elseif part ~= "." then
      parts[#parts + 1] = part
    end
  end
  return table.concat(parts, "/")
end
local function relative(from_dir, to)
  local a, b = {}, {}
  for part in from_dir:gmatch("[^/]+") do a[#a + 1] = part end
  for part in to:gmatch("[^/]+") do b[#b + 1] = part end
  local i = 1
  while i <= #a and i < #b and a[i] == b[i] do i = i + 1 end
  local out = {}
  for _ = i, #a do out[#out + 1] = ".." end
  for j = i, #b do out[#out + 1] = b[j] end
  return table.concat(out, "/")
end

recipe{
  name = "module",
  summary = "a C++ module renamed: its declaration, its partitions' and every import of it",
  args = { "old name", "new name" },
  run = function(old, new)
    local n = sub{
      pattern = "{:head: ('export' %s+)? ('module' / 'import') %s+ :} " .. quote(old) .. " &(%s* [;:])",
      with = "{head}" .. as_is(new),
      files = sources(),
      scope = "code and comments",  -- doc comments name modules too; a string is someone's data
    }
    if n == 0 then error("no declaration or import of module " .. old .. " in the workspace", 0) end
  end,
}

-- An #include "...", #include <...> or a header unit's import, its path captured.
local include_head = [[{:head: ('#' %s* 'include' / ('export' %s+)? 'import') %s* ["<] :}]]
local include_tail = [[{:tail: [">] :}]]

recipe{
  name = "file",
  summary = "a file moved, and every #include and import of it changed to match",
  args = { "old path", "new path" },
  run = function(old, new)
    old, new = normal(old), normal(new)
    if read(old) == nil then error(old .. ": no such file in the workspace", 0) end
    if read(new) ~= nil then error(new .. ": a file is there already", 0) end
    -- Each source's includes: the spelling that names the old file, put
    -- as the one that names the new.
    local changed = {}
    local uses = match(include_head .. " {:spelled: [^\">]+ :} " .. include_tail, sources(),
                       { scope = "code and comments" })
    for _, use in ipairs(uses) do
      local src, spelled = use.path, use.spelled
      local here = dir_of(src)
      local now
      if normal(join(here, spelled)) == old then
        -- Relative to the file that includes it (from its own new folder, when it moves too).
        now = relative(src == old and dir_of(new) or here, new)
      elseif spelled == old then
        now = new
      elseif old:sub(-#spelled - 1) == "/" .. spelled then
        -- Through an include folder (-Iinclude): the same folder for the new one.
        local folder = old:sub(1, #old - #spelled)
        if new:sub(1, #folder) == folder then now = new:sub(#folder + 1) end
      elseif src == old and dir_of(old) ~= dir_of(new) and read(normal(join(here, spelled))) ~= nil then
        -- The moved file's own includes, relative to where it was.
        now = relative(dir_of(new), normal(join(here, spelled)))
      end
      if now ~= nil and now ~= spelled then
        local key = src .. "\0" .. spelled
        if not changed[key] then
          changed[key] = true
          sub{
            pattern = include_head .. " " .. quote(spelled) .. " " .. include_tail,
            with = "{head}" .. as_is(now) .. "{tail}",
            files = { src },
            scope = "code and comments",
          }
        end
      end
    end
    move(old, new)
  end,
}

local function declares(text, module)
  for _, line in ipairs(lines(text)) do
    local name = trimmed(line):match("^export%s+module%s+([^%s;:]+)") or trimmed(line):match("^module%s+([^%s;:]+)")
    if name == module then return true end
  end
  return false
end

local function imports(text, module)
  for _, line in ipairs(lines(text)) do
    local name = trimmed(line):match("^export%s+import%s+([^%s;]+)%s*;") or trimmed(line):match("^import%s+([^%s;]+)%s*;")
    if name == module then return true end
  end
  return false
end

-- Where an import goes: after the last import, else after the module's
-- declaration, else after the last #include, else at the top.
local function import_line(text)
  local after_import, after_module, after_include = nil, nil, nil
  for i, line in ipairs(lines(text)) do
    local t = trimmed(line)
    if t:match("^import%s") or t:match("^export%s+import%s") then after_import = i + 1
    elseif t:match("^export%s+module%s+[^;]+;") or t:match("^module%s+[^;]+;") then after_module = i + 1
    elseif t:match("^#%s*include") then after_include = i + 1 end
  end
  return after_import or after_module or after_include or 1
end

recipe{
  name = "import",
  summary = "import MODULE; added to every C++ source that uses NAME and does not import it",
  args = { "name", "module" },
  run = function(name, module)
    local done = {}
    -- A name in a comment or a string is not a use.
    for _, use in ipairs(match(quote(name), sources(), { word = true, scope = "code" })) do
      if not done[use.path] then
        done[use.path] = true
        local text = read(use.path)
        if not declares(text, module) and not imports(text, module) then
          insert(use.path, import_line(text), "import " .. module .. ";")
        end
      end
    end
  end,
}
