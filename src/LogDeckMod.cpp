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
    }
    lock.lock();
    gViewLog = gLog;
    gViewOut = gOut;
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
char gCode[4096] = "print('halo')";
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

void dragScroll() {
  if (ImGui::IsWindowHovered() && ImGui::IsMouseDragging(0))
    ImGui::SetScrollY(ImGui::GetScrollY() - ImGui::GetIO().MouseDelta.y);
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

void logTab(float w) {
  ImGui::Checkbox("Pause", &gSet.pause);
  ImGui::SameLine();
  if (ImGui::Button("Bersihkan")) job("clear");
  ImGui::SameLine();
  if (ImGui::Button("Simpan")) job("save");
  ImGui::SetNextItemWidth(w * 0.1f);
  if (ImGui::Combo("Level", &gLevel, "V\0D\0I\0W\0E\0")) gSet.level = std::string(1, "VDIWE"[gLevel]);
  ImGui::SameLine();
  ImGui::SetNextItemWidth(w * 0.22f);
  if (ImGui::InputText("Cari", gFilter, sizeof(gFilter))) gSet.filter = gFilter;
  ImGui::BeginChild("isi");
  const bool bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 5.0f;
  for (const auto &line : gViewLog) {
    const char level = line[0];
    const ImVec4 color = level == 'E' || level == 'F' ? ImVec4(1, .35f, .35f, 1)
                         : level == 'W'               ? ImVec4(1, .85f, .35f, 1)
                                                      : ImVec4(1, 1, 1, 1);
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextWrapped("%s", line.c_str());
    ImGui::PopStyleColor();
  }
  dragScroll();
  if (bottom && !ImGui::IsMouseDown(0)) ImGui::SetScrollHereY(1.0f);
  ImGui::EndChild();
}

void scriptTab(float h) {
  ImGui::InputTextMultiline("##kode", gCode, sizeof(gCode), ImVec2(-1, h * 0.25f));
  if (ImGui::Button("Run")) job("run");
  ImGui::SameLine();
  if (ImGui::Button("Run script.lua")) job("file");
  ImGui::SameLine();
  if (ImGui::Button("Reset Lua")) job("reset");
  ImGui::BeginChild("hasil");
  for (const auto &line : gViewOut) ImGui::TextWrapped("%s", line.c_str());
  dragScroll();
  ImGui::EndChild();
}

void buildUi(float w, float h) {
  std::vector<ImVec4> rects;
  ImGui::SetNextWindowPos(ImVec2(w * 0.02f, h * 0.3f), ImGuiCond_FirstUseEver);
  ImGui::Begin("##tombol", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize);
  if (ImGui::Button(gOpen ? "TUTUP" : "LOG", ImVec2(h * 0.14f, h * 0.09f))) gOpen = !gOpen;
  addRect(rects);
  ImGui::End();

  const bool shown = gOpen;
  if (shown) {
    ImGui::SetNextWindowPos(ImVec2(w * 0.18f, h * 0.05f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(w * 0.64f, h * 0.8f), ImGuiCond_FirstUseEver);
    ImGui::Begin("LogDeck", &gOpen, ImGuiWindowFlags_NoCollapse);
    addRect(rects);
    std::lock_guard<std::mutex> lock(gMutex);
    if (ImGui::BeginTabBar("tabs")) {
      if (ImGui::BeginTabItem("Log")) {
        logTab(w);
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem("Script")) {
        scriptTab(h);
        ImGui::EndTabItem();
      }
      ImGui::EndTabBar();
    }
  }
  if (shown) ImGui::End();
  std::lock_guard<std::mutex> lock(gMutex);
  gRects = std::move(rects);
  const bool want = ImGui::GetIO().WantTextInput;
  if (want != gWantText) {
    gWantText = want;
    gWake.notify_one(); // worker yang membuka/menutup keyboard
  }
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
    ImFontConfig font;
    font.SizePixels = h / 32.0f;
    io.Fonts->AddFontDefault(&font);
    ImGui::GetStyle().ScaleAllSizes(h / 400.0f);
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
                        .description("Tombol LOG melayang: log game + Lua")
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