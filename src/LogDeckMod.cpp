// LogDeck: lihat logcat proses Minecraft di layar + jalankan script Lua.
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "pl/Mod.hpp"
#include "pl/ModMenu.hpp"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

namespace {

namespace mm = pl::modmenu;
using Clock = std::chrono::steady_clock;
constexpr const char *kId = "logdeck";

// Dibagi antara thread menu dan thread worker (dijaga gMutex).
std::mutex gMutex;
std::condition_variable gWake;
struct Settings {
  bool enabled = true, show = true, pause = false;
  int lines = 14, size = 28;
  std::string level = "V", filter, code;
} gSet;
std::deque<std::string> gJobs; // run, file, clear, save, reset
bool gQuit = false;

// Hanya disentuh thread worker.
std::deque<std::string> gLog, gOut;
double gClearedAt = 0;
std::string gModDir;
lua_State *gLua = nullptr;
Clock::time_point gDeadline;

void out(const std::string &text) {
  size_t start = 0;
  do {
    size_t end = text.find('\n', start);
    gOut.push_back(text.substr(start, end == std::string::npos ? end : end - start));
    if (gOut.size() > 30) gOut.pop_front();
    start = end == std::string::npos ? end : end + 1;
  } while (start != std::string::npos);
}

int rank(char level) {
  const std::string order = "VDIWEF";
  const size_t i = order.find(level);
  return i == std::string::npos ? 0 : static_cast<int>(i);
}

void readLog(const Settings &s) {
  char cmd[96];
  std::snprintf(cmd, sizeof(cmd), "logcat -d -v epoch --pid=%d -t 500 2>&1", getpid());
  FILE *pipe = popen(cmd, "r");
  if (!pipe) return;
  gLog.clear();
  char line[1024];
  while (std::fgets(line, sizeof(line), pipe)) {
    double time = 0;
    int pid = 0, tid = 0, offset = 0;
    char level = 0;
    if (std::sscanf(line, "%lf %d %d %c %n", &time, &pid, &tid, &level, &offset) < 4) continue;
    if (time <= gClearedAt || rank(level) < rank(s.level[0])) continue;
    std::string text = std::string(1, level) + " " + (line + offset);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (!s.filter.empty() && text.find(s.filter) == std::string::npos) continue;
    gLog.push_back(std::move(text));
    if (gLog.size() > 300) gLog.pop_front();
  }
  pclose(pipe);
}

int luaPrint(lua_State *L) {
  std::string text;
  for (int i = 1, n = lua_gettop(L); i <= n; ++i) {
    if (i > 1) text += "  ";
    text += luaL_tolstring(L, i, nullptr);
    lua_pop(L, 1);
  }
  out(text.substr(0, 2000));
  return 0;
}

int luaClear(lua_State *) {
  gOut.clear();
  return 0;
}

// logs() -> tabel berisi baris log yang sedang tampil
int luaLogs(lua_State *L) {
  lua_createtable(L, static_cast<int>(gLog.size()), 0);
  int i = 0;
  for (const auto &line : gLog) {
    lua_pushlstring(L, line.data(), line.size());
    lua_rawseti(L, -2, ++i);
  }
  return 1;
}

// Hentikan script yang jalan lebih dari 2 detik (mis. while true).
void limit(lua_State *L, lua_Debug *) {
  if (Clock::now() > gDeadline) luaL_error(L, "script dihentikan: lebih dari 2 detik");
}

void resetLua() {
  if (gLua) lua_close(gLua);
  gLua = luaL_newstate();
  if (!gLua) return;
  const luaL_Reg libs[] = {{"_G", luaopen_base},          {LUA_TABLIBNAME, luaopen_table},
                           {LUA_STRLIBNAME, luaopen_string}, {LUA_MATHLIBNAME, luaopen_math},
                           {LUA_UTF8LIBNAME, luaopen_utf8},  {LUA_COLIBNAME, luaopen_coroutine}};
  for (const auto &lib : libs) {
    luaL_requiref(gLua, lib.name, lib.func, 1);
    lua_pop(gLua, 1);
  }
  lua_register(gLua, "print", luaPrint);
  lua_register(gLua, "clear", luaClear);
  lua_register(gLua, "logs", luaLogs);
}

void run(const std::string &code) {
  if (!gLua) return;
  gDeadline = Clock::now() + std::chrono::seconds(2);
  lua_sethook(gLua, limit, LUA_MASKCOUNT, 10000);
  if (luaL_loadbufferx(gLua, code.data(), code.size(), "script", "t") != LUA_OK ||
      lua_pcall(gLua, 0, 0, 0) != LUA_OK) {
    const char *error = lua_tostring(gLua, -1);
    out(std::string("error: ") + (error ? error : "?"));
  }
  lua_settop(gLua, 0);
}

std::vector<std::string> paths(const char *name) {
  return {std::string("/storage/emulated/0/Download/") + name, gModDir + "/" + name};
}

void runFile() {
  for (const auto &path : paths("script.lua")) {
    FILE *file = std::fopen(path.c_str(), "rb");
    if (!file) continue;
    std::string code;
    char buffer[4096];
    size_t n;
    while (code.size() < 256 * 1024 && (n = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
      code.append(buffer, n);
    std::fclose(file);
    out("> " + path);
    run(code);
    return;
  }
  out("script.lua tidak ketemu / tidak bisa dibaca");
}

void save() {
  for (const auto &path : paths("logdeck.txt")) {
    FILE *file = std::fopen(path.c_str(), "w");
    if (!file) continue;
    for (const auto &line : gLog) std::fprintf(file, "%s\n", line.c_str());
    std::fclose(file);
    out("tersimpan: " + path);
    return;
  }
  out("gagal menyimpan log");
}

std::string clip(const std::string &text) {
  size_t n = 110;
  if (text.size() <= n) return text;
  while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80) --n; // jaga UTF-8
  return text.substr(0, n) + "...";
}

void draw(const Settings &s) {
  std::vector<mm::DrawCommand> commands;
  if (s.show) {
    float y = s.size * 5.0f;
    auto add = [&](const std::string &text, uint32_t color) {
      mm::DrawCommand c;
      c.type = mm::DrawCommandType::Text;
      c.x = s.size * 2.0f;
      c.y = y;
      c.size = static_cast<float>(s.size);
      c.color = color;
      c.text = clip(text);
      commands.push_back(c);
      y += s.size * 1.2f;
    };
    const size_t count = static_cast<size_t>(s.lines);
    for (size_t i = gLog.size() > count ? gLog.size() - count : 0; i < gLog.size(); ++i) {
      const char level = gLog[i][0];
      add(gLog[i], level == 'E' || level == 'F' ? 0xFFFF5555
                   : level == 'W'               ? 0xFFFFDD55
                                                : 0xFFFFFFFF);
    }
    for (size_t i = gOut.size() > 8 ? gOut.size() - 8 : 0; i < gOut.size(); ++i)
      add("[lua] " + gOut[i], 0xFF55FF88);
  }
  mm::submitDrawCommands(kId, commands);
}

void worker() {
  resetLua();
  std::unique_lock<std::mutex> lock(gMutex);
  while (!gQuit) {
    const Settings s = gSet;
    std::deque<std::string> jobs;
    jobs.swap(gJobs);
    lock.unlock();
    for (const auto &job : jobs) {
      if (job == "run") run(s.code);
      if (job == "file") runFile();
      if (job == "save") save();
      if (job == "reset") resetLua(), out("Lua di-reset");
      if (job == "clear") {
        timespec now{};
        clock_gettime(CLOCK_REALTIME, &now);
        gClearedAt = now.tv_sec + now.tv_nsec / 1e9;
        gLog.clear();
        gOut.clear();
      }
    }
    if (s.enabled) {
      if (!s.pause) readLog(s);
      draw(s);
    }
    lock.lock();
    gWake.wait_for(lock, std::chrono::seconds(1), [] { return gQuit || !gJobs.empty(); });
  }
  lock.unlock();
  if (gLua) lua_close(gLua);
  gLua = nullptr;
}

void onConfig(std::string_view, std::string_view key, std::string_view value) {
  std::lock_guard<std::mutex> lock(gMutex);
  const std::string v(value);
  const bool on = v == "true" || v == "1";
  if (key == "show") gSet.show = on;
  else if (key == "pause") gSet.pause = on;
  else if (key == "lines") gSet.lines = std::clamp(std::atoi(v.c_str()), 3, 30);
  else if (key == "size") gSet.size = std::clamp(std::atoi(v.c_str()), 14, 48);
  else if (key == "level" && !v.empty()) gSet.level = v;
  else if (key == "filter") gSet.filter = v;
  else if (key == "code") gSet.code = v;
  else gJobs.emplace_back(key); // tombol
  gWake.notify_one();
}

void buildMenu() {
  using Type = mm::ConfigControlTypeV2;
  mm::ConfigSchemaBuilder schema;
  schema.category("log", "Log").category("script", "Script").defaultCategory("log");
  auto add = [&](const char *category, const char *key, const char *title, Type type,
                 const char *value = "", const char *min = "", const char *max = "") {
    mm::ConfigNodeV2 node;
    node.id = node.key = key;
    node.category = category;
    node.title = title;
    node.type = type;
    node.defaultValue = value;
    node.minValue = min;
    node.maxValue = max;
    if (type == Type::SliderInt) node.step = "1";
    if (type == Type::Text) node.maxLength = 100;
    if (type == Type::MultilineText) node.maxLength = 2000;
    if (type == Type::Choice)
      for (const char *level : {"V", "D", "I", "W", "E"}) {
        mm::ConfigOptionV2 option;
        option.value = option.label = level;
        node.options.push_back(option);
      }
    schema.node(node);
  };
  add("log", "show", "Tampilkan di layar", Type::Toggle, "true");
  add("log", "pause", "Pause", Type::Toggle, "false");
  add("log", "level", "Level minimum", Type::Choice, "V");
  add("log", "filter", "Cari teks", Type::Text);
  add("log", "lines", "Jumlah baris", Type::SliderInt, "14", "3", "30");
  add("log", "size", "Ukuran teks", Type::SliderInt, "28", "14", "48");
  add("log", "clear", "Bersihkan", Type::Button);
  add("log", "save", "Simpan ke file", Type::Button);
  add("script", "code", "Kode Lua", Type::MultilineText, "print('halo')");
  add("script", "run", "Run", Type::Button);
  add("script", "file", "Run script.lua", Type::Button);
  add("script", "reset", "Reset Lua", Type::Button);
  mm::setConfigSchemaJson(kId, schema.toJson());
}

class LogDeckMod {
  std::thread mThread;

public:
  bool load() {
    gModDir = pl::mod::NativeMod::current()->getModDir().string();
    return true;
  }

  bool enable() {
    gSet = Settings{};
    gSet.code = "print('halo')";
    gQuit = false;
    const bool ok = mm::ModuleBuilder(kId, "LogDeck")
                        .description("Log game + run Lua")
                        .defaultEnabled(true)
                        .onToggle([](std::string_view, bool enabled) {
                          std::lock_guard<std::mutex> lock(gMutex);
                          gSet.enabled = enabled;
                        })
                        .onConfigChanged(onConfig)
                        .registerModule();
    if (!ok) return false;
    buildMenu();
    mThread = std::thread(worker);
    return true;
  }

  bool disable() {
    {
      std::lock_guard<std::mutex> lock(gMutex);
      gQuit = true;
    }
    gWake.notify_one();
    if (mThread.joinable()) mThread.join();
    mm::unregisterModule(kId);
    return true;
  }
};

LogDeckMod gMod;

} // namespace

PL_REGISTER_MOD(LogDeckMod, gMod);
