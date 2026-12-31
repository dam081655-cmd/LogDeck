// LogDeck: lihat logcat proses Minecraft di layar + jalankan script Lua.
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <dlfcn.h>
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

#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include "imgui_internal.h"
#include "pl/Input.hpp"
#include "pl/Mod.hpp"
#include "pl/ModMenu.hpp"
#include "pl/memory/Hook.hpp"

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
  bool enabled = true, pause = false;
  std::string level = "V", filter, code;
} gSet;
std::deque<std::string> gJobs; // run, file, clear, save, reset
bool gQuit = false;
bool gWantText = false;                  // GUI butuh keyboard
std::deque<std::string> gViewLog, gViewOut; // salinan untuk GUI

// Hanya disentuh thread worker.
std::deque<std::string> gLog, gOut;
double gClearedAt = 0;
std::string gStatus, gViewStatus = "waiting for logs"; // gViewStatus dijaga gMutex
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
  if (!pipe) {
    gStatus = "cannot run logcat";
    return;
  }
  int total = 0;
  std::string other;
  gLog.clear();
  char line[1024];
  while (std::fgets(line, sizeof(line), pipe)) {
    double time = 0;
    int pid = 0, tid = 0, offset = 0;
    char level = 0;
    if (std::sscanf(line, "%lf %d %d %c %n", &time, &pid, &tid, &level, &offset) < 4) {
      if (line[0] != '-') other = line;
      continue;
    }
    ++total;
    if (time <= gClearedAt || rank(level) < rank(s.level[0])) continue;
    std::string text = std::string(1, level) + " " + (line + offset);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (!s.filter.empty() && text.find(s.filter) == std::string::npos) continue;
    gLog.push_back(std::move(text));
    if (gLog.size() > 300) gLog.pop_front();
  }
  pclose(pipe);
  gStatus = "read " + std::to_string(total) + " lines, showing " + std::to_string(gLog.size());
  if (total == 0 && !other.empty()) gStatus += " | " + other;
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
  if (Clock::now() > gDeadline) luaL_error(L, "script stopped: ran longer than 2 seconds");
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
  out("script.lua not found or not readable");
}

void save() {
  for (const auto &path : paths("logdeck.txt")) {
    FILE *file = std::fopen(path.c_str(), "w");
    if (!file) continue;
    for (const auto &line : gLog) std::fprintf(file, "%s\n", line.c_str());
    std::fclose(file);
    out("saved: " + path);
    return;
  }
  out("failed to save log");
}

void worker() {
  resetLua();
  bool keyboard = false;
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
      if (job == "clearout") gOut.clear();
      if (job == "reset") resetLua(), out("Lua reset");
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
    }
    lock.lock();
    gViewLog = gLog;
    gViewOut = gOut;
    gViewStatus = gStatus;
    if (keyboard != gWantText) {
      keyboard = gWantText;
      lock.unlock();
      keyboard ? pl::input::showKeyboard() : pl::input::hideKeyboard();
      lock.lock();
    }
    gWake.wait_for(lock, std::chrono::seconds(1),
                   [&] { return gQuit || !gJobs.empty() || keyboard != gWantText; });
  }
  lock.unlock();
  if (gLua) lua_close(gLua);
  gLua = nullptr;
}

// ---------- ClickGUI (ImGui) ----------
struct Input {
  int type; // 0 sentuhan, 1 teks, 2 tombol
  float x = 0, y = 0;
  bool down = false;
  unsigned int ch = 0;
  std::string text;
};
std::deque<Input> gInput;   // dijaga gMutex
std::vector<ImVec4> gRects; // area jendela, dijaga gMutex
int gPointer = -1;          // jari yang sedang dipakai GUI
EGLContext gContext = EGL_NO_CONTEXT;
EGLBoolean (*gSwap)(EGLDisplay, EGLSurface) = nullptr;
pl::memory::HookHandle gSwapHook;
bool gOpen = false;
char gCode[4096] = "print('hello')";
char gFilter[100] = "";
int gLevel = 0;

bool onTouch(const pl::input::TouchEvent &e) {
  std::lock_guard<std::mutex> lock(gMutex);
  if (!gSet.enabled) return false;
  if (gPointer < 0 && (e.action == 0 || e.action == 5)) {
    for (const auto &r : gRects)
      if (e.x >= r.x && e.y >= r.y && e.x <= r.z && e.y <= r.w) gPointer = e.pointerId;
    if (gPointer != e.pointerId) return false; // di luar GUI: teruskan ke game
    gInput.push_back({0, e.x, e.y, true});
    return true;
  }
  if (e.pointerId != gPointer) return false;
  const bool up = e.action == 1 || e.action == 3 || e.action == 6;
  gInput.push_back({0, e.x, e.y, !up});
  if (up) gPointer = -1;
  return true;
}

bool onText(const pl::input::TextInputEvent &e) {
  std::lock_guard<std::mutex> lock(gMutex);
  if (!gSet.enabled || !gWantText) return false;
  gInput.push_back({1, 0, 0, false, 0, e.text});
  return true;
}

bool onKey(const pl::input::KeyEvent &e) {
  std::lock_guard<std::mutex> lock(gMutex);
  if (!gSet.enabled || !gWantText) return false;
  if (e.isKeyDown) gInput.push_back({2, static_cast<float>(e.keyCode), 0, false, e.unicodeChar, {}});
  return true;
}

void feedInput(ImGuiIO &io) {
  std::deque<Input> events;
  {
    std::lock_guard<std::mutex> lock(gMutex);
    events.swap(gInput);
  }
  for (const auto &e : events) {
    if (e.type == 0) {
      io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
      io.AddMousePosEvent(e.x, e.y);
      io.AddMouseButtonEvent(0, e.down);
    } else if (e.type == 1) {
      io.AddInputCharactersUTF8(e.text.c_str());
    } else {
      // kode tombol Android: 67 hapus, 66 enter
      const int code = static_cast<int>(e.x);
      const ImGuiKey key = code == 67   ? ImGuiKey_Backspace
                           : code == 66 ? ImGuiKey_Enter
                                        : ImGuiKey_None;
      if (key != ImGuiKey_None) {
        io.AddKeyEvent(key, true);
        io.AddKeyEvent(key, false);
      } else if (e.ch) {
        io.AddInputCharacter(e.ch);
      }
    }
  }
}

void addRect(std::vector<ImVec4> &rects) {
  const ImVec2 p = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
  rects.emplace_back(p.x, p.y, p.x + size.x, p.y + size.y);
}

// dipanggil saat gMutex terkunci
void job(const char *name) {
  gSet.code = gCode;
  gJobs.emplace_back(name);
  gWake.notify_one();
}

struct Theme {
  const char *name;
  ImVec4 bg, panel, item, text, accent;
};
const Theme kThemes[] = {
    {"Black & White", {.04f, .04f, .04f, .97f}, {0, 0, 0, 1}, {.13f, .13f, .13f, 1}, {.95f, .95f, .95f, 1}, {1, 1, 1, 1}},
    {"Light", {.96f, .96f, .96f, .98f}, {1, 1, 1, 1}, {.87f, .87f, .87f, 1}, {.07f, .07f, .07f, 1}, {.05f, .05f, .05f, 1}},
    {"Teal", {.07f, .09f, .12f, .97f}, {.04f, .05f, .07f, 1}, {.14f, .17f, .22f, 1}, {.90f, .93f, .96f, 1}, {.16f, .78f, .66f, 1}},
    {"Blue", {.06f, .08f, .14f, .97f}, {.03f, .04f, .09f, 1}, {.12f, .16f, .28f, 1}, {.90f, .93f, 1, 1}, {.36f, .62f, 1, 1}},
    {"Purple", {.09f, .06f, .13f, .97f}, {.05f, .03f, .08f, 1}, {.20f, .13f, .28f, 1}, {.95f, .91f, 1, 1}, {.72f, .48f, 1, 1}},
    {"Red", {.11f, .05f, .06f, .97f}, {.07f, .02f, .03f, 1}, {.24f, .11f, .13f, 1}, {1, .92f, .92f, 1}, {1, .36f, .40f, 1}},
};
constexpr int kThemeCount = static_cast<int>(sizeof(kThemes) / sizeof(kThemes[0]));
int gTheme = 0;

ImVec4 mix(const ImVec4 &a, const ImVec4 &b, float t) {
  return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w);
}

// Warna tulisan di atas warna aksen (hitam atau putih).
ImVec4 inkOn(const ImVec4 &c) {
  return c.x * .3f + c.y * .59f + c.z * .11f > .5f ? ImVec4(0, 0, 0, 1) : ImVec4(1, 1, 1, 1);
}

void applyTheme() {
  const Theme &t = kThemes[gTheme];
  ImVec4 *c = ImGui::GetStyle().Colors;
  c[ImGuiCol_WindowBg] = c[ImGuiCol_PopupBg] = t.bg;
  c[ImGuiCol_ChildBg] = c[ImGuiCol_ScrollbarBg] = t.panel;
  c[ImGuiCol_Text] = t.text;
  c[ImGuiCol_TextDisabled] = mix(t.text, t.bg, .45f);
  c[ImGuiCol_Border] = c[ImGuiCol_Separator] = mix(t.item, t.text, .15f);
  c[ImGuiCol_FrameBg] = c[ImGuiCol_Button] = c[ImGuiCol_Tab] = t.item;
  c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_ButtonHovered] = c[ImGuiCol_TabHovered] = mix(t.item, t.accent, .18f);
  c[ImGuiCol_FrameBgActive] = c[ImGuiCol_ButtonActive] = c[ImGuiCol_TabSelected] = mix(t.item, t.accent, .32f);
  c[ImGuiCol_TabSelectedOverline] = c[ImGuiCol_ScrollbarGrabActive] = t.accent;
  c[ImGuiCol_ScrollbarGrab] = mix(t.panel, t.accent, .35f);
  c[ImGuiCol_ScrollbarGrabHovered] = mix(t.panel, t.accent, .6f);
  c[ImGuiCol_TextSelectedBg] = c[ImGuiCol_ResizeGrip] = ImVec4(t.accent.x, t.accent.y, t.accent.z, .35f);
}

// Logo: kotak membulat dengan tiga baris "log" yang bergerak.
void drawLogo(ImDrawList *d, ImVec2 p, float s) {
  const ImVec4 &accent = kThemes[gTheme].accent;
  const ImU32 fill = ImGui::GetColorU32(accent), ink = ImGui::GetColorU32(inkOn(accent));
  d->AddRectFilled(p, ImVec2(p.x + s, p.y + s), fill, s * 0.28f);
  const float time = static_cast<float>(ImGui::GetTime());
  for (int i = 0; i < 3; ++i) {
    const float y = p.y + s * (0.30f + 0.20f * i);
    const float length = 0.28f + 0.20f * (0.5f + 0.5f * ImSin(time * 2.2f + i * 1.9f));
    d->AddCircleFilled(ImVec2(p.x + s * 0.23f, y), s * 0.055f, ink);
    d->AddLine(ImVec2(p.x + s * 0.36f, y), ImVec2(p.x + s * (0.36f + length), y), ink, s * 0.09f);
  }
}

// Bergerak halus menuju target.
void approach(float &value, float target) {
  value += (target - value) * ImMin(ImGui::GetIO().DeltaTime * 14.0f, 1.0f);
}

// Geser jendela aktif selama item terakhir ditahan.
void dragWindow() {
  if (!ImGui::IsItemActive()) return;
  const ImVec2 p = ImGui::GetWindowPos(), d = ImGui::GetIO().MouseDelta;
  ImGui::SetWindowPos(ImVec2(p.x + d.x, p.y + d.y));
}

// Tombol pilihan; yang aktif diberi warna aksen.
bool chip(const char *label, bool active, float width) {
  if (active) {
    const ImVec4 &accent = kThemes[gTheme].accent;
    ImGui::PushStyleColor(ImGuiCol_Button, accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, accent);
    ImGui::PushStyleColor(ImGuiCol_Text, inkOn(accent));
  }
  const bool pressed = ImGui::Button(label, ImVec2(width, 0));
  if (active) ImGui::PopStyleColor(3);
  return pressed;
}

// Area gulir: scrollbar selalu tampil, isi juga bisa digeser dengan jari.
void beginScroll(const char *id) {
  ImGui::BeginChild(id, ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_AlwaysVerticalScrollbar);
}

void dragScroll() {
  // jangan bentrok dengan geseran pada scrollbar
  const float edge = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().ScrollbarSize;
  if (ImGui::IsWindowHovered() && ImGui::IsMouseDragging(0) && ImGui::GetIO().MouseClickedPos[0].x < edge)
    ImGui::SetScrollY(ImGui::GetScrollY() - ImGui::GetIO().MouseDelta.y);
}

void logTab() {
  const float gap = ImGui::GetStyle().ItemSpacing.x;
  const float third = (ImGui::GetContentRegionAvail().x - gap * 2) / 3;
  if (ImGui::Button(gSet.pause ? "Resume" : "Pause", ImVec2(third, 0))) gSet.pause = !gSet.pause;
  ImGui::SameLine();
  if (ImGui::Button("Clear", ImVec2(third, 0))) job("clear");
  ImGui::SameLine();
  if (ImGui::Button("Save to file", ImVec2(third, 0))) job("save");

  const char *names[] = {"All", "Debug", "Info", "Warn", "Error"};
  const char *codes[] = {"V", "D", "I", "W", "E"};
  const float fifth = (ImGui::GetContentRegionAvail().x - gap * 4) / 5;
  for (int i = 0; i < 5; ++i) {
    if (i) ImGui::SameLine();
    if (chip(names[i], gLevel == i, fifth)) {
      gLevel = i;
      gSet.level = codes[i];
    }
  }

  ImGui::SetNextItemWidth(-ImGui::GetFrameHeight() * 2 - gap);
  if (ImGui::InputTextWithHint("##search", "Search logs...", gFilter, sizeof(gFilter))) gSet.filter = gFilter;
  ImGui::SameLine();
  if (ImGui::Button("Reset", ImVec2(-1, 0))) {
    gFilter[0] = 0;
    gSet.filter.clear();
  }

  ImGui::TextDisabled("%s%s", gSet.pause ? "PAUSED | " : "", gViewStatus.c_str());
  beginScroll("log");
  const bool bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 5.0f;
  if (gViewLog.empty()) ImGui::TextDisabled("No log lines to show.");
  for (const auto &line : gViewLog) {
    const char level = line[0];
    const bool light = kThemes[gTheme].bg.x > .5f;
    const ImVec4 color = level == 'E' || level == 'F' ? ImVec4(light ? .75f : 1.0f, light ? .05f : .42f, light ? .05f : .42f, 1)
                         : level == 'W'               ? ImVec4(light ? .60f : 1.0f, light ? .40f : .82f, light ? .0f : .40f, 1)
                                                      : kThemes[gTheme].text;
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextWrapped("%s", line.c_str());
    ImGui::PopStyleColor();
  }
  dragScroll();
  if (bottom && !ImGui::IsMouseDown(0)) ImGui::SetScrollHereY(1.0f);
  ImGui::EndChild();
}

void scriptTab(float h) {
  ImGui::TextDisabled("Lua code");
  ImGui::InputTextMultiline("##code", gCode, sizeof(gCode), ImVec2(-1, h * 0.22f));
  const float gap = ImGui::GetStyle().ItemSpacing.x;
  const float quarter = (ImGui::GetContentRegionAvail().x - gap * 3) / 4;
  if (chip("Run", true, quarter)) job("run");
  ImGui::SameLine();
  if (ImGui::Button("Run file", ImVec2(quarter, 0))) job("file");
  ImGui::SameLine();
  if (ImGui::Button("Reset Lua", ImVec2(quarter, 0))) job("reset");
  ImGui::SameLine();
  if (ImGui::Button("Clear output", ImVec2(quarter, 0))) job("clearout");
  ImGui::TextDisabled("Output");
  beginScroll("output");
  if (gViewOut.empty()) ImGui::TextDisabled("Press Run to see results here.");
  for (const auto &line : gViewOut) ImGui::TextWrapped("%s", line.c_str());
  dragScroll();
  ImGui::EndChild();
}

void themeTab() {
  ImGui::TextDisabled("Choose a theme");
  for (int i = 0; i < kThemeCount; ++i) {
    ImGui::PushID(i);
    const float height = ImGui::GetFrameHeight() * 1.2f;
    ImGui::PushStyleColor(ImGuiCol_Button, kThemes[i].accent);
    if (ImGui::Button("##swatch", ImVec2(height, height))) gTheme = i + kThemeCount;
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (ImGui::Button(kThemes[i].name, ImVec2(-1, height))) gTheme = i + kThemeCount;
    ImGui::PopID();
    if (gTheme >= kThemeCount) { // baru dipilih: terapkan dan simpan
      gTheme -= kThemeCount;
      applyTheme();
      if (FILE *file = std::fopen((gModDir + "/theme.txt").c_str(), "w")) {
        std::fprintf(file, "%d", gTheme);
        std::fclose(file);
      }
    }
  }
}

// Tombol logo melayang: tap untuk buka/tutup, tahan lalu geser untuk pindah.
void logoButton(float w, float h, std::vector<ImVec4> &rects) {
  static bool moved = false;
  static float press = 0;
  const float size = h * 0.11f, pad = size * 0.18f;
  ImGui::SetNextWindowPos(ImVec2(w * 0.03f, h * 0.32f), ImGuiCond_FirstUseEver);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::Begin("##logo", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                   ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove);
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImGui::InvisibleButton("logo", ImVec2(size + pad * 2, size + pad * 2));
  if (ImGui::IsItemActivated()) moved = false;
  if (ImGui::IsItemActive() && ImGui::IsMouseDragging(0)) {
    moved = true;
    dragWindow();
  }
  if (ImGui::IsItemDeactivated() && !moved) gOpen = !gOpen;
  approach(press, ImGui::IsItemActive() ? 1.0f : 0.0f);
  ImDrawList *d = ImGui::GetWindowDrawList();
  const float shrink = size * 0.08f * press;
  drawLogo(d, ImVec2(p.x + pad + shrink, p.y + pad + shrink), size - shrink * 2);
  // cincin berdenyut saat jendela tertutup
  if (!gOpen) {
    const float wave = ImFmod(static_cast<float>(ImGui::GetTime()) * 0.7f, 1.0f);
    ImVec4 ring = kThemes[gTheme].accent;
    ring.w = 0.6f * (1.0f - wave);
    const float grow = pad * wave;
    d->AddRect(ImVec2(p.x + pad - grow, p.y + pad - grow), ImVec2(p.x + pad + size + grow, p.y + pad + size + grow),
               ImGui::GetColorU32(ring), size * 0.3f, 0, 3.0f);
  }
  addRect(rects);
  ImGui::End();
  ImGui::PopStyleVar();
}

void mainWindow(float w, float h, float anim, std::vector<ImVec4> &rects) {
  static ImVec2 position(-1, -1);
  if (position.x < 0) position = ImVec2(w * 0.18f, h * 0.06f);
  ImGui::SetNextWindowPos(ImVec2(position.x, position.y + (1.0f - anim) * h * 0.07f));
  ImGui::SetNextWindowSize(ImVec2(w * 0.62f, h * 0.84f), ImGuiCond_FirstUseEver);
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, anim);
  ImGui::Begin("##logdeck", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove);
  if (gOpen) addRect(rects);

  // Header: logo + nama, sekaligus pegangan untuk menggeser.
  const float bar = ImGui::GetFrameHeight() * 1.2f;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const float width = ImGui::GetContentRegionAvail().x;
  ImGui::InvisibleButton("header", ImVec2(width - bar - ImGui::GetStyle().ItemSpacing.x, bar));
  if (ImGui::IsItemActive()) {
    position.x = ImClamp(position.x + ImGui::GetIO().MouseDelta.x, 0.0f, w * 0.8f);
    position.y = ImClamp(position.y + ImGui::GetIO().MouseDelta.y, 0.0f, h * 0.8f);
  }
  ImDrawList *d = ImGui::GetWindowDrawList();
  drawLogo(d, p, bar);
  const float textY = p.y + (bar - ImGui::GetFontSize()) * 0.5f;
  d->AddText(ImVec2(p.x + bar * 1.3f, textY), ImGui::GetColorU32(ImGuiCol_Text), "LogDeck");
  ImGui::SameLine();
  if (ImGui::Button("X", ImVec2(bar, bar))) gOpen = false;
  // garis aksen yang tumbuh saat dibuka
  const ImVec2 line = ImGui::GetCursorScreenPos();
  d->AddRectFilled(line, ImVec2(line.x + width * anim, line.y + 3), ImGui::GetColorU32(kThemes[gTheme].accent));
  ImGui::Dummy(ImVec2(0, 3));

  {
    std::lock_guard<std::mutex> lock(gMutex);
    static int current = 0;
    static float fade = 1;
    if (ImGui::BeginTabBar("tabs")) {
      const char *names[] = {"Logs", "Script", "Theme"};
      for (int i = 0; i < 3; ++i) {
        if (!ImGui::BeginTabItem(names[i])) continue;
        if (current != i) current = i, fade = 0;
        approach(fade, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, anim * fade);
        if (i == 0) logTab();
        if (i == 1) scriptTab(h);
        if (i == 2) themeTab();
        ImGui::PopStyleVar();
        ImGui::EndTabItem();
      }
      ImGui::EndTabBar();
    }
  }
  ImGui::End();
  ImGui::PopStyleVar();
}

void buildUi(float w, float h) {
  std::vector<ImVec4> rects;
  logoButton(w, h, rects);
  static float anim = 0;
  approach(anim, gOpen ? 1.0f : 0.0f);
  if (gOpen || anim > 0.02f) mainWindow(w, h, ImMax(anim, 0.01f), rects);
  std::lock_guard<std::mutex> lock(gMutex);
  gRects = std::move(rects);
  const bool want = ImGui::GetIO().WantTextInput;
  if (want != gWantText) {
    gWantText = want;
    gWake.notify_one(); // worker yang membuka/menutup keyboard
  }
}

// Font halus dari sistem Android + tema gelap membulat.
void setupLook(float h) {
  ImGuiIO &io = ImGui::GetIO();
  const float size = h / 30.0f;
  ImFont *font = nullptr;
  for (const char *path : {"/system/fonts/Roboto-Regular.ttf", "/system/fonts/DroidSans.ttf"}) {
    if (access(path, R_OK) == 0) font = io.Fonts->AddFontFromFileTTF(path, size);
    if (font) break;
  }
  if (!font) {
    ImFontConfig fallback;
    fallback.SizePixels = size;
    io.Fonts->AddFontDefault(&fallback);
  }

  ImGui::StyleColorsDark();
  ImGuiStyle &style = ImGui::GetStyle();
  style.WindowRounding = 14;
  style.WindowBorderSize = 1;
  style.ChildRounding = style.FrameRounding = style.TabRounding = 6;
  style.WindowPadding = ImVec2(10, 10);
  style.FramePadding = ImVec2(8, 7);
  style.ItemSpacing = ImVec2(6, 6);
  style.ScrollbarSize = 6;
  style.ScrollbarRounding = 8;
  style.ScaleAllSizes(h / 400.0f);
  if (FILE *file = std::fopen((gModDir + "/theme.txt").c_str(), "r")) {
    int saved = 0;
    if (std::fscanf(file, "%d", &saved) == 1 && saved >= 0 && saved < kThemeCount) gTheme = saved;
    std::fclose(file);
  }
  applyTheme();
}

void render(EGLDisplay display, EGLSurface surface) {
  EGLint w = 0, h = 0;
  eglQuerySurface(display, surface, EGL_WIDTH, &w);
  eglQuerySurface(display, surface, EGL_HEIGHT, &h);
  const EGLContext context = eglGetCurrentContext();
  if (context == EGL_NO_CONTEXT || w < 200 || h < 200) return;
  if (context != gContext) { // pertama kali, atau konteks GL diganti
    ImGui::SetCurrentContext(ImGui::CreateContext());
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    setupLook(static_cast<float>(h));
    ImGui_ImplOpenGL3_Init("#version 300 es");
    gContext = context;
  }
  ImGuiIO &io = ImGui::GetIO();
  io.DisplaySize = ImVec2(static_cast<float>(w), static_cast<float>(h));
  static Clock::time_point last = Clock::now();
  const auto now = Clock::now();
  io.DeltaTime = std::max(std::chrono::duration<float>(now - last).count(), 0.001f);
  last = now;
  feedInput(io);
  ImGui_ImplOpenGL3_NewFrame();
  ImGui::NewFrame();
  buildUi(io.DisplaySize.x, io.DisplaySize.y);
  ImGui::Render();
  GLint framebuffer = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
}

EGLBoolean swapDetour(EGLDisplay display, EGLSurface surface) {
  bool enabled;
  {
    std::lock_guard<std::mutex> lock(gMutex);
    enabled = gSet.enabled;
  }
  if (enabled) render(display, surface);
  return gSwap(display, surface);
}

bool installGui() {
  void *egl = dlopen("libEGL.so", RTLD_NOW);
  void *target = egl ? dlsym(egl, "eglSwapBuffers") : nullptr;
  if (!target) return false;
  gSwapHook = pl::memory::HookHandle(target, reinterpret_cast<void *>(swapDetour),
                                     reinterpret_cast<void **>(&gSwap));
  static bool registered = false; // tidak ada API untuk melepas callback
  if (!registered) {
    pl::input::registerTouchCallback(onTouch);
    pl::input::registerTextInputCallback(onText);
    pl::input::registerKeyCallback(onKey);
    registered = true;
  }
  return gSwapHook.installed();
}

class LogDeckMod {
  std::thread mThread;

public:
  bool load() {
    gModDir = pl::mod::NativeMod::current()->getModDir().string();
    return true;
  }

  bool enable() {
    gQuit = false;
    if (!installGui()) return false;
    const bool ok = mm::ModuleBuilder(kId, "LogDeck")
                        .description("Floating game log viewer and Lua runner")
                        .defaultEnabled(true)
                        .onToggle([](std::string_view, bool enabled) {
                          std::lock_guard<std::mutex> lock(gMutex);
                          gSet.enabled = enabled;
                        })
                        .registerModule();
    if (!ok) return false;
    mThread = std::thread(worker);
    return true;
  }

  bool disable() {
    gSwapHook.reset();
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
