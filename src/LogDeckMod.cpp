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
#include <cstring>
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
  ImVec4 bg, side, card, text, accent;
};
// HSV latar lalu aksen. Default: hitam putih.
float gHsv[2][3] = {{0, 0, 0}, {0, 0, 1}};
Theme gColors;
ImFont *gBig = nullptr;

ImVec4 rgb(int hex) { return ImVec4((hex >> 16 & 255) / 255.f, (hex >> 8 & 255) / 255.f, (hex & 255) / 255.f, 1); }
const Theme &theme() { return gColors; }
float unit() { return ImGui::GetFontSize(); }
ImVec4 mix(const ImVec4 &a, const ImVec4 &b, float t) {
  return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w);
}
// GetColorU32 ikut mengalikan alpha style, jadi animasi pudar berlaku juga.
ImU32 col(ImVec4 c, float alpha = 1) {
  c.w *= alpha;
  return ImGui::GetColorU32(c);
}
ImVec4 gray() { return mix(theme().text, theme().card, .45f); }
ImVec4 fill() { return mix(theme().card, theme().text, .09f); }
float luma(const ImVec4 &c) { return c.x * .3f + c.y * .59f + c.z * .11f; }
ImVec4 inkOn(const ImVec4 &c) { return luma(c) > .6f ? ImVec4(0, 0, 0, 1) : ImVec4(1, 1, 1, 1); }
ImVec4 hsv(const float *v) {
  ImVec4 c(0, 0, 0, 1);
  ImGui::ColorConvertHSVtoRGB(v[0], v[1], v[2], c.x, c.y, c.z);
  return c;
}

void applyTheme() {
  Theme &t = gColors;
  t.bg = hsv(gHsv[0]);
  t.text = inkOn(t.bg);
  t.side = mix(t.bg, t.text, .06f);
  t.card = mix(t.bg, t.text, .11f);
  t.accent = hsv(gHsv[1]);
  // aksen yang hampir sama terangnya dengan latar digeser supaya tetap terlihat
  const bool plain = gHsv[1][1] < .1f;
  if (ImFabs(luma(t.accent) - luma(t.bg)) < (plain ? .25f : .1f)) t.accent = plain ? t.text : mix(t.accent, t.text, .5f);
  ImVec4 *c = ImGui::GetStyle().Colors;
  c[ImGuiCol_WindowBg] = c[ImGuiCol_PopupBg] = t.bg;
  c[ImGuiCol_ChildBg] = c[ImGuiCol_ScrollbarBg] = c[ImGuiCol_Border] = ImVec4(0, 0, 0, 0);
  c[ImGuiCol_Text] = t.text;
  c[ImGuiCol_TextDisabled] = gray();
  c[ImGuiCol_FrameBg] = c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_FrameBgActive] = t.card;
  c[ImGuiCol_ScrollbarGrab] = c[ImGuiCol_ScrollbarGrabHovered] = c[ImGuiCol_ScrollbarGrabActive] = fill();
  c[ImGuiCol_TextSelectedBg] = ImVec4(t.accent.x, t.accent.y, t.accent.z, .35f);
  c[ImGuiCol_ResizeGrip] = c[ImGuiCol_ResizeGripHovered] = c[ImGuiCol_ResizeGripActive] = ImVec4(0, 0, 0, 0);
}

void saveTheme() {
  if (FILE *file = std::fopen((gModDir + "/theme.txt").c_str(), "w")) {
    for (const auto &color : gHsv) std::fprintf(file, "%f %f %f ", color[0], color[1], color[2]);
    std::fclose(file);
  }
}

// Logo: ikon aplikasi dengan tiga baris "log" yang bergerak.
void drawLogo(ImDrawList *d, ImVec2 p, float s) {
  const ImU32 back = col(theme().accent), ink = col(inkOn(theme().accent));
  d->AddRectFilled(p, ImVec2(p.x + s, p.y + s), back, s * 0.24f);
  const float time = static_cast<float>(ImGui::GetTime());
  for (int i = 0; i < 3; ++i) {
    const float y = p.y + s * (0.30f + 0.20f * i);
    const float length = 0.28f + 0.20f * (0.5f + 0.5f * ImSin(time * 2.2f + i * 1.9f));
    d->AddCircleFilled(ImVec2(p.x + s * 0.23f, y), s * 0.055f, ink);
    d->AddLine(ImVec2(p.x + s * 0.36f, y), ImVec2(p.x + s * (0.36f + length), y), ink, s * 0.09f);
  }
}

void approach(float &value, float target) {
  value += (target - value) * ImMin(ImGui::GetIO().DeltaTime * 14.0f, 1.0f);
}

// Animasi pegas ala iOS: sedikit memantul lalu diam.
struct Spring {
  float x = 0, v = 0;
  float to(float target) {
    const float dt = ImMin(ImGui::GetIO().DeltaTime, 1.0f / 30);
    v += (320 * (target - x) - 30 * v) * dt;
    return x += v * dt;
  }
};

void dragWindow() {
  if (!ImGui::IsItemActive()) return;
  const ImVec2 p = ImGui::GetWindowPos(), d = ImGui::GetIO().MouseDelta;
  ImGui::SetWindowPos(ImVec2(p.x + d.x, p.y + d.y));
}

// Ketukan yang sebenarnya geseran tidak dihitung.
bool tap(const char *id, ImVec2 size) {
  return ImGui::InvisibleButton(id, size) &&
         ImGui::GetIO().MouseDragMaxDistanceSqr[0] < unit() * unit() * 0.25f;
}

void boldText(ImDrawList *d, ImFont *font, float size, ImVec2 p, ImU32 color, const char *text) {
  d->AddText(font, size, p, color, text);
  d->AddText(font, size, ImVec2(p.x + size * 0.035f, p.y), color, text);
}

void centerText(ImDrawList *d, ImVec2 p, ImVec2 size, ImU32 color, const char *text) {
  const ImVec2 t = ImGui::CalcTextSize(text);
  d->AddText(ImVec2(p.x + (size.x - t.x) / 2, p.y + (size.y - t.y) / 2), color, text);
}

// kind: 0 terisi, 1 berwarna lembut, 2 teks saja
bool pill(const char *label, float width, int kind) {
  const ImVec2 p = ImGui::GetCursorScreenPos(), size(width, unit() * 1.9f);
  const bool pressed = tap(label, size);
  const float dim = ImGui::IsItemActive() ? .55f : 1;
  const ImVec4 &accent = theme().accent;
  ImDrawList *d = ImGui::GetWindowDrawList();
  if (kind < 2)
    d->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), col(accent, (kind ? .18f : 1) * dim), size.y / 2);
  centerText(d, p, size, col(kind ? accent : inkOn(accent), dim), label);
  return pressed;
}

// Switch iOS
bool toggle(const char *id, bool on) {
  const ImVec2 p = ImGui::GetCursorScreenPos(), size(unit() * 2.6f, unit() * 1.55f);
  const bool pressed = tap(id, size);
  float *t = ImGui::GetStateStorage()->GetFloatRef(ImGui::GetItemID(), on ? 1.0f : 0.0f);
  approach(*t, on ? 1.0f : 0.0f);
  ImDrawList *d = ImGui::GetWindowDrawList();
  d->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), col(mix(fill(), theme().accent, *t)), size.y / 2);
  d->AddCircleFilled(ImVec2(p.x + size.y / 2 + (size.x - size.y) * *t, p.y + size.y / 2), size.y / 2 - 3,
                     col(mix(gray(), inkOn(theme().accent), *t)));
  return pressed;
}

// Segmented control dengan penanda yang meluncur.
bool segmented(const char *const *names, int count, int &current, Spring &thumb, float width) {
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const float height = unit() * 1.8f, part = width / count;
  bool changed = false;
  ImDrawList *d = ImGui::GetWindowDrawList();
  d->AddRectFilled(p, ImVec2(p.x + width, p.y + height), col(theme().card), unit() * .55f);
  const float x = p.x + thumb.to(static_cast<float>(current)) * part;
  d->AddRectFilled(ImVec2(x + 3, p.y + 3), ImVec2(x + part - 3, p.y + height - 3), col(fill()), unit() * .45f);
  for (int i = 0; i < count; ++i) {
    ImGui::SetCursorScreenPos(ImVec2(p.x + part * i, p.y));
    if (tap(names[i], ImVec2(part, height))) current = i, changed = true;
    centerText(d, ImVec2(p.x + part * i, p.y), ImVec2(part, height), col(theme().text, current == i ? 1 : .7f), names[i]);
  }
  ImGui::SetCursorScreenPos(p);
  ImGui::Dummy(ImVec2(width, height));
  return changed;
}

// Kartu membulat yang bisa digeser dengan jari, lengkap dengan luncuran (momentum).
void beginCard(const char *id, ImVec2 size) {
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), col(theme().card), unit() * .8f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(unit() * .7f, unit() * .6f));
  ImGui::BeginChild(id, size, ImGuiChildFlags_AlwaysUseWindowPadding,
                    ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
  ImGui::PopStyleVar();
}

void endCard() {
  const ImGuiIO &io = ImGui::GetIO();
  ImGuiStorage *store = ImGui::GetStateStorage();
  float *speed = store->GetFloatRef(ImGui::GetID("speed"), 0);
  bool *held = store->GetBoolRef(ImGui::GetID("held"), false);
  if (ImGui::IsMouseClicked(0) && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
    *held = true, *speed = 0;
  if (!io.MouseDown[0]) *held = false;
  if (*held) {
    if (ImGui::IsMouseDragging(0)) {
      ImGui::SetScrollY(ImGui::GetScrollY() - io.MouseDelta.y);
      *speed = ImLerp(*speed, -io.MouseDelta.y / io.DeltaTime, .5f);
    }
  } else if (ImFabs(*speed) > 8) {
    const float dt = ImMin(io.DeltaTime, 1.0f / 30); // satu frame macet tidak boleh bikin loncat
    ImGui::SetScrollY(ImGui::GetScrollY() + *speed * dt);
    *speed *= 1 - 4 * dt;
  } else {
    *speed = 0;
  }
  // indikator gulir tipis seperti iOS
  const float max = ImGui::GetScrollMaxY();
  if (max > 0) {
    const ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    const float pad = unit() * .5f, track = s.y - pad * 2, bar = ImMax(track * s.y / (s.y + max), unit());
    const float y = p.y + pad + (track - bar) * ImClamp(ImGui::GetScrollY() / max, 0.0f, 1.0f);
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x + s.x - 8, y), ImVec2(p.x + s.x - 4, y + bar), col(gray(), .6f), 2);
  }
  ImGui::EndChild();
}

void hairline(float indent) {
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x + indent, p.y), ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y),
                                      col(theme().text, .1f), 1);
  ImGui::Dummy(ImVec2(0, 1));
}

void logPage() {
  const float u = unit(), width = ImGui::GetContentRegionAvail().x;
  // kolom cari dengan ikon kaca pembesar
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const float field = u * 1.9f;
  const bool searching = gFilter[0] != 0;
  ImDrawList *d = ImGui::GetWindowDrawList();
  d->AddRectFilled(p, ImVec2(p.x + width, p.y + field), col(theme().card), u * .6f);
  d->AddCircle(ImVec2(p.x + u * .9f, p.y + field * .46f), u * .3f, col(gray()), 0, 2.5f);
  d->AddLine(ImVec2(p.x + u * 1.11f, p.y + field * .46f + u * .21f), ImVec2(p.x + u * 1.38f, p.y + field * .46f + u * .48f),
             col(gray()), 2.5f);
  ImGui::SetCursorScreenPos(ImVec2(p.x + u * 1.6f, p.y));
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(u * .2f, (field - u) / 2));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
  ImGui::SetNextItemWidth(width - u * 3.8f);
  if (ImGui::InputTextWithHint("##search", "Search", gFilter, sizeof(gFilter))) gSet.filter = gFilter;
  ImGui::PopStyleColor();
  ImGui::PopStyleVar();
  if (searching) {
    ImGui::SetCursorScreenPos(ImVec2(p.x + width - field, p.y));
    if (tap("erase", ImVec2(field, field))) {
      gFilter[0] = 0;
      gSet.filter.clear();
    }
    const ImVec2 c(p.x + width - field / 2, p.y + field / 2);
    d->AddCircleFilled(c, u * .48f, col(gray()));
    const float r = u * .18f;
    d->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col(theme().card), 2.5f);
    d->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x - r, c.y + r), col(theme().card), 2.5f);
  }
  ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + field + u * .5f));
  static const char *levels[] = {"All", "Debug", "Info", "Warn", "Error"};
  static Spring thumb;
  if (segmented(levels, 5, gLevel, thumb, width)) gSet.level = std::string(1, "VDIWE"[gLevel]);
  ImGui::Dummy(ImVec2(0, u * .1f));

  beginCard("log", ImVec2(width, ImGui::GetContentRegionAvail().y - u * 3.0f));
  const bool bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 5.0f;
  const float speed = ImGui::GetStateStorage()->GetFloat(ImGui::GetID("speed"), 0);
  if (gViewLog.empty()) ImGui::TextDisabled("No log lines to show.");
  for (const auto &line : gViewLog) {
    if (line.size() < 2) continue;
    const char level = line[0];
    const bool error = level == 'E' || level == 'F';
    const ImVec2 at = ImGui::GetCursorScreenPos(), end(at.x + u * 1.15f, at.y + u * 1.15f);
    const char letter[] = {level, 0};
    ImDrawList *list = ImGui::GetWindowDrawList();
    list->AddRectFilled(at, end, col(error ? theme().text : fill()), u * .3f);
    if (level == 'W') list->AddRect(at, end, col(theme().text, .8f), u * .3f, 0, 2);
    centerText(list, at, ImVec2(u * 1.15f, u * 1.15f), col(error ? theme().card : level == 'W' ? theme().text : gray()),
               letter);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + u * 1.7f);
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(line.c_str() + 2);
    ImGui::PopTextWrapPos();
    hairline(u * 1.7f);
  }
  if (bottom && speed == 0 && !ImGui::IsMouseDown(0)) ImGui::SetScrollHereY(1.0f);
  endCard();

  // toolbar bawah: switch Live, status, Clear, Save
  ImGui::Dummy(ImVec2(0, u * .1f));
  const ImVec2 bar = ImGui::GetCursorScreenPos();
  ImGui::SetCursorScreenPos(ImVec2(bar.x, bar.y + u * .18f));
  if (toggle("live", !gSet.pause)) gSet.pause = !gSet.pause;
  d = ImGui::GetWindowDrawList();
  d->AddText(ImVec2(bar.x + u * 3.1f, bar.y + u * .45f), col(theme().text), gSet.pause ? "Paused" : "Live");
  d->PushClipRect(bar, ImVec2(bar.x + width - u * 9, bar.y + u * 2), true);
  d->AddText(ImVec2(bar.x + u * 6.6f, bar.y + u * .45f), col(gray()), gViewStatus.c_str());
  d->PopClipRect();
  ImGui::SetCursorScreenPos(ImVec2(bar.x + width - u * 8.4f, bar.y));
  if (pill("Clear", u * 4, 2)) job("clear");
  ImGui::SameLine();
  if (pill("Save", u * 4, 1)) job("save");
}

void scriptPage() {
  const float u = unit(), width = ImGui::GetContentRegionAvail().x;
  ImGui::TextDisabled("Lua code");
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(u * .7f, u * .6f));
  ImGui::InputTextMultiline("##code", gCode, sizeof(gCode), ImVec2(width, ImGui::GetContentRegionAvail().y * .36f));
  ImGui::PopStyleVar();
  if (pill("Run", u * 5.5f, 0)) job("run");
  ImGui::SameLine();
  if (pill("Run file", u * 5.5f, 1)) job("file");
  ImGui::SameLine(width - u * 11.4f);
  if (pill("Reset Lua", u * 5, 2)) job("reset");
  ImGui::SameLine();
  if (pill("Clear output", u * 6, 2)) job("clearout");
  ImGui::TextDisabled("Output");
  beginCard("output", ImVec2(width, ImGui::GetContentRegionAvail().y));
  if (gViewOut.empty()) ImGui::TextDisabled("Press Run to see results here.");
  for (const auto &line : gViewOut) ImGui::TextWrapped("%s", line.c_str());
  endCard();
}

// Slider warna: ubah satu komponen HSV, latarnya gradasi hasil tiap nilai.
void colorSlider(const char *name, float *color, int part) {
  const float u = unit(), width = ImGui::GetContentRegionAvail().x - u, h = u * .9f;
  ImGui::TextDisabled("%s", name);
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImGui::InvisibleButton(name, ImVec2(width, u * 1.4f));
  if (ImGui::IsItemActive()) {
    color[part] = ImClamp((ImGui::GetIO().MousePos.x - p.x) / width, 0.0f, part ? 1.0f : .999f);
    // memilih hue dari putih/hitam langsung terlihat warnanya
    if (part == 0 && color[1] < .05f) color[1] = .8f;
    if (part == 0 && color[2] < .15f) color[2] = .6f;
    applyTheme();
  }
  if (ImGui::IsItemDeactivated()) saveTheme();
  ImDrawList *d = ImGui::GetWindowDrawList();
  const float mid = p.y + u * .7f;
  const auto sample = [&](float t) {
    float v[3] = {color[0], color[1], color[2]};
    v[part] = ImMin(t, .999f);
    if (part == 0) v[1] = v[2] = 1;
    return col(hsv(v));
  };
  d->AddCircleFilled(ImVec2(p.x, mid), h / 2, sample(0));
  d->AddCircleFilled(ImVec2(p.x + width, mid), h / 2, sample(1));
  for (int i = 0; i < 6; ++i) {
    const ImU32 left = sample(i / 6.f), right = sample((i + 1) / 6.f);
    d->AddRectFilledMultiColor(ImVec2(p.x + width * i / 6, mid - h / 2), ImVec2(p.x + width * (i + 1) / 6, mid + h / 2),
                               left, right, right, left);
  }
  const ImVec2 knob(p.x + width * color[part], mid);
  d->AddCircleFilled(knob, u * .7f, col(ImVec4(1, 1, 1, 1)));
  d->AddCircle(knob, u * .7f, col(ImVec4(0, 0, 0, .45f)), 0, 2);
  d->AddCircleFilled(knob, u * .42f, col(hsv(color)));
}

void themePage() {
  const float u = unit(), width = ImGui::GetContentRegionAvail().x;
  static const char *targets[] = {"Accent", "Background"};
  static Spring thumb;
  static int target = 0;
  segmented(targets, 2, target, thumb, width);
  float *color = gHsv[target == 0 ? 1 : 0];

  beginCard("picker", ImVec2(width, u * 10.2f));
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + u * .5f);
  ImGui::BeginGroup();
  colorSlider("Hue", color, 0);
  colorSlider("Saturation", color, 1);
  colorSlider("Brightness", color, 2);
  ImGui::EndGroup();
  ImGui::EndChild();

  const int quick[] = {0xFFFFFF, 0x8E8E93, 0x000000, 0xFF453A, 0xFF9F0A, 0xFFD60A, 0x30D158, 0x40C8E0, 0x0A84FF, 0xBF5AF2};
  const float cell = width / 10;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  for (int i = 0; i < 10; ++i) {
    ImGui::PushID(i);
    ImGui::SetCursorScreenPos(ImVec2(p.x + cell * i, p.y));
    const ImVec4 swatch = rgb(quick[i]);
    if (tap("swatch", ImVec2(cell, u * 2.2f))) {
      ImGui::ColorConvertRGBtoHSV(swatch.x, swatch.y, swatch.z, color[0], color[1], color[2]);
      applyTheme();
      saveTheme();
    }
    const ImVec2 c(p.x + cell * (i + .5f), p.y + u * 1.1f);
    ImGui::GetWindowDrawList()->AddCircleFilled(c, u * .75f, col(swatch));
    ImGui::GetWindowDrawList()->AddCircle(c, u * .75f, col(gray()), 0, 1.5f);
    ImGui::PopID();
  }
  if (pill("Reset to black & white", width, 1)) {
    const float base[2][3] = {{0, 0, 0}, {0, 0, 1}};
    std::memcpy(gHsv, base, sizeof(gHsv));
    applyTheme();
    saveTheme();
  }
}

// Ikon menu: kotak membulat ala Pengaturan iOS, warnanya ikut tema.
void drawIcon(ImDrawList *d, int icon, ImVec2 p, float s, bool selected) {
  const ImVec2 c(p.x + s / 2, p.y + s / 2);
  const ImVec4 back = selected ? inkOn(theme().accent) : fill();
  const ImU32 ink = col(selected ? theme().accent : theme().text);
  const float t = s * .085f;
  const auto at = [&](float x, float y) { return ImVec2(c.x + x * s, c.y + y * s); };
  d->AddRectFilled(p, ImVec2(p.x + s, p.y + s), col(back), s * .26f);
  if (icon == 0) {
    for (int i = -1; i <= 1; ++i) {
      d->AddCircleFilled(at(-.23f, i * .19f), t * .7f, ink);
      d->AddLine(at(-.1f, i * .19f), at(i ? .27f : .16f, i * .19f), ink, t);
    }
  } else if (icon == 1) {
    const ImVec2 left[] = {at(-.14f, -.17f), at(-.3f, 0), at(-.14f, .17f)};
    const ImVec2 right[] = {at(.14f, -.17f), at(.3f, 0), at(.14f, .17f)};
    d->AddPolyline(left, 3, ink, 0, t);
    d->AddPolyline(right, 3, ink, 0, t);
    d->AddLine(at(.06f, -.24f), at(-.06f, .24f), ink, t);
  } else {
    d->AddCircle(c, s * .28f, ink, 0, t);
    d->PathArcTo(c, s * .14f, -IM_PI / 2, IM_PI / 2);
    d->PathFillConvex(ink);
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
  const float shrink = size * 0.08f * press;
  drawLogo(ImGui::GetWindowDrawList(), ImVec2(p.x + pad + shrink, p.y + pad + shrink), size - shrink * 2);
  addRect(rects);
  ImGui::End();
  ImGui::PopStyleVar();
}

void mainWindow(float w, float h, float anim, std::vector<ImVec4> &rects) {
  static ImVec2 position(-1, -1);
  static int current = 0;
  static Spring marker, slide{1, 0};
  if (position.x < 0) position = ImVec2(w * 0.17f, h * 0.05f);
  const float alpha = ImClamp(anim, 0.0f, 1.0f);
  ImGui::SetNextWindowPos(ImVec2(position.x, position.y + (1.0f - anim) * h * 0.12f));
  ImGui::SetNextWindowSizeConstraints(ImVec2(w * .6f, h * .78f), ImVec2(w, h));
  ImGui::SetNextWindowSize(ImVec2(w * 0.68f, h * 0.9f), ImGuiCond_FirstUseEver);
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::Begin("##logdeck", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar);
  if (gOpen) addRect(rects);

  const float u = unit(), side = u * 8.4f, top = u * 3.4f, row = u * 2.4f, gap = u * .25f;
  const ImVec2 p = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
  const float rounding = ImGui::GetStyle().WindowRounding;
  // bayangan lembut di belakang jendela
  for (int i = 1; i <= 8; ++i) {
    const float g = u * .12f * i;
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(p.x - g, p.y - g + u * .3f), ImVec2(p.x + size.x + g, p.y + size.y + g + u * .3f),
                                                  col(ImVec4(0, 0, 0, 1), .045f), rounding + g);
  }
  ImDrawList *d = ImGui::GetWindowDrawList();
  d->AddRectFilled(p, ImVec2(p.x + side, p.y + size.y), col(theme().side), rounding, ImDrawFlags_RoundCornersLeft);

  const auto move = [&](const char *id, ImVec2 at, ImVec2 area) {
    ImGui::SetCursorScreenPos(at);
    ImGui::InvisibleButton(id, area);
    if (ImGui::IsItemActive()) {
      position.x = ImClamp(position.x + ImGui::GetIO().MouseDelta.x, 0.0f, w * 0.8f);
      position.y = ImClamp(position.y + ImGui::GetIO().MouseDelta.y, 0.0f, h * 0.8f);
    }
  };
  move("drag1", p, ImVec2(side, top));
  drawLogo(d, ImVec2(p.x + u, p.y + u * .9f), u * 1.7f);
  boldText(d, ImGui::GetFont(), u, ImVec2(p.x + u * 3.2f, p.y + u * 1.25f), col(theme().text), "LogDeck");

  // menu samping
  const char *names[] = {"Logs", "Script", "Theme"};
  const float y = p.y + top + marker.to(static_cast<float>(current)) * (row + gap);
  d->AddRectFilled(ImVec2(p.x + u * .5f, y), ImVec2(p.x + side - u * .5f, y + row), col(theme().accent), u * .65f);
  for (int i = 0; i < 3; ++i) {
    const ImVec2 at(p.x + u * .5f, p.y + top + i * (row + gap));
    ImGui::SetCursorScreenPos(at);
    if (tap(names[i], ImVec2(side - u, row)) && current != i) current = i, slide = Spring{};
    drawIcon(d, i, ImVec2(at.x + u * .5f, at.y + (row - u * 1.6f) / 2), u * 1.6f, i == current);
    d->AddText(ImVec2(at.x + u * 2.7f, at.y + (row - u) / 2), col(i == current ? inkOn(theme().accent) : theme().text), names[i]);
  }

  // judul besar + tombol tutup bulat
  move("drag2", ImVec2(p.x + side, p.y), ImVec2(size.x - side - u * 3, top));
  ImFont *big = gBig ? gBig : ImGui::GetFont();
  boldText(d, big, u * 1.55f, ImVec2(p.x + side + u, p.y + u * .95f), col(theme().text), names[current]);
  const ImVec2 c(p.x + size.x - u * 1.7f, p.y + u * 1.7f);
  ImGui::SetCursorScreenPos(ImVec2(c.x - u, c.y - u));
  if (tap("close", ImVec2(u * 2, u * 2))) gOpen = false;
  d->AddCircleFilled(c, u * .75f, col(fill(), ImGui::IsItemActive() ? .5f : 1));
  const float r = u * .24f;
  d->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col(gray()), u * .11f);
  d->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x - r, c.y + r), col(gray()), u * .11f);

  // halaman: meluncur masuk dari kanan sambil memudar
  const float t = slide.to(1);
  ImGui::SetCursorScreenPos(ImVec2(p.x + side + u + (1 - t) * u * 5, p.y + top));
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha * ImClamp(t, 0.0f, 1.0f));
  ImGui::PushID(current);
  ImGui::BeginChild("page", ImVec2(size.x - side - u * 2, size.y - top - u * .7f), ImGuiChildFlags_None,
                    ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
  {
    std::lock_guard<std::mutex> lock(gMutex);
    if (current == 0) logPage();
    if (current == 1) scriptPage();
    if (current == 2) themePage();
  }
  ImGui::EndChild();
  ImGui::PopID();
  ImGui::PopStyleVar();
  ImGui::End();
  ImGui::PopStyleVar(2);
}

void buildUi(float w, float h) {
  std::vector<ImVec4> rects;
  logoButton(w, h, rects);
  static Spring anim;
  const float a = anim.to(gOpen ? 1.0f : 0.0f);
  if (gOpen || a > 0.02f) mainWindow(w, h, ImMax(a, 0.01f), rects);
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
  gBig = nullptr;
  for (const char *path : {"/system/fonts/Roboto-Regular.ttf", "/system/fonts/DroidSans.ttf"}) {
    if (access(path, R_OK) == 0) font = io.Fonts->AddFontFromFileTTF(path, size);
    if (font) gBig = io.Fonts->AddFontFromFileTTF(path, size * 1.55f);
    if (font) break;
  }
  if (!font) {
    ImFontConfig fallback;
    fallback.SizePixels = size;
    io.Fonts->AddFontDefault(&fallback);
  }

  ImGui::StyleColorsDark();
  ImGuiStyle &style = ImGui::GetStyle();
  style.WindowRounding = size * 1.2f;
  style.FrameRounding = style.ChildRounding = size * .7f;
  style.WindowBorderSize = style.ChildBorderSize = style.FrameBorderSize = 0;
  style.ItemSpacing = ImVec2(size * .4f, size * .4f);
  style.ScrollbarSize = size * .25f;
  if (FILE *file = std::fopen((gModDir + "/theme.txt").c_str(), "r")) {
    float v[6];
    if (std::fscanf(file, "%f %f %f %f %f %f", v, v + 1, v + 2, v + 3, v + 4, v + 5) == 6 &&
        std::all_of(v, v + 6, [](float x) { return x >= 0 && x <= 1; }))
      std::memcpy(gHsv, v, sizeof(gHsv));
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
