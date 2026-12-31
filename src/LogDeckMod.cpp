// LogDeck: lihat logcat proses Minecraft di layar + jalankan script Lua.
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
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
  int source = 0; // 0 semua, 1 game, 2 plugin
} gSet;
std::deque<std::string> gJobs; // run, file, clear, save, reset
bool gQuit = false;
bool gWantText = false;                  // GUI butuh keyboard
std::deque<std::string> gViewLog, gViewOut; // salinan untuk GUI

struct Plugin {
  std::string name, tag, needle, last, about, error;
  double errorToast = 0;
  bool announced = false;
  double seen = 0, toastAt = 0;
  int count = 0;
  bool loaded = false, failed = false;
};
std::vector<Plugin> gViewPlugins; // salinan untuk GUI, dijaga gMutex
std::deque<std::string> gToasts;  // dijaga gMutex
bool gPopup = true;               // dijaga gMutex

// Hanya disentuh thread worker.
std::vector<Plugin> gPlugins;
std::deque<std::string> gNewToasts;
bool gPrimed = false; // log lama saat baru nyala tidak bikin popup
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

std::string lower(std::string text) {
  for (auto &c : text)
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  return text;
}

double realNow() {
  timespec now{};
  clock_gettime(CLOCK_REALTIME, &now);
  return now.tv_sec + now.tv_nsec / 1e9;
}

std::string jsonText(const std::string &json, const char *key) {
  size_t at = json.find(std::string("\"") + key + "\"");
  if (at != std::string::npos) at = json.find(':', at);
  if (at != std::string::npos) at = json.find('"', at);
  if (at == std::string::npos) return "";
  const size_t stop = json.find('"', at + 1);
  return stop == std::string::npos ? "" : json.substr(at + 1, stop - at - 1);
}

void loadPlugins() {
  gPlugins.clear();
  std::error_code error;
  const auto root = std::filesystem::path(gModDir).parent_path();
  for (std::filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
    FILE *file = std::fopen((it->path() / "manifest.json").c_str(), "rb");
    if (!file) continue;
    char buffer[4096];
    const std::string json(buffer, std::fread(buffer, 1, sizeof(buffer), file));
    std::fclose(file);
    Plugin m;
    m.name = jsonText(json, "name");
    if (m.name.empty()) continue;
    m.tag = lower(m.name);
    m.about = jsonText(json, "description");
    std::string plain = m.tag;
    plain.erase(std::remove(plain.begin(), plain.end(), ' '), plain.end());
    if (m.about.empty() && plain.find("netherwater") != std::string::npos) m.about = "Lets you place water in the Nether";
    const std::string entry = jsonText(json, "entry");
    if (entry.size() > 3 && entry.compare(entry.size() - 3, 3, ".so") == 0) m.needle = "/" + entry;
    gPlugins.push_back(std::move(m));
  }
}

// Mod dianggap ke-load kalau file .so-nya ada di memori proses game.
void checkLoaded() {
  FILE *file = std::fopen("/proc/self/maps", "r");
  if (!file) return;
  for (auto &m : gPlugins) m.loaded = false;
  char line[1024];
  while (std::fgets(line, sizeof(line), file))
    for (auto &m : gPlugins)
      if (!m.needle.empty() && std::strstr(line, m.needle.c_str())) m.loaded = true, m.failed = false;
  std::fclose(file);
  // sekali per sesi: kasih tahu mod ke-load dan fungsinya
  for (auto &m : gPlugins)
    if (m.loaded && !m.announced && m.error.empty() && m.tag != "logdeck") {
      m.announced = true;
      gNewToasts.push_back(m.name + " loaded, no errors" + (m.about.empty() ? "" : " - " + m.about));
    }
}

std::string tagOf(const std::string &entry) {
  std::string tag = entry.substr(0, entry.find(':'));
  while (!tag.empty() && tag.back() == ' ') tag.pop_back();
  return tag;
}

bool sameTag(const std::string &tag, const std::string &name) {
  return tag == name || tag.rfind(name + "/", 0) == 0;
}

// Catat aktivitas mod dari log-nya.
void track(double time, const char *entry, char level) {
  const std::string all = lower(entry), tag = tagOf(all);
  const char *colon = std::strchr(entry, ':');
  std::string message = colon ? colon + 1 : entry;
  while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) message.pop_back();
  const bool bad = rank(level) >= rank('E');
  for (auto &m : gPlugins) {
    // baris error yang menyebut file .so mod ini (gagal load / crash) juga dihitung miliknya
    const bool blamed = !m.needle.empty() && (bad || all.find("dlopen failed") != std::string::npos) &&
                        all.find(lower(m.needle.substr(1))) != std::string::npos;
    if (!(sameTag(tag, m.tag) || blamed) || time <= m.seen) continue;
    m.seen = time;
    ++m.count;
    m.last = message;
    if (bad || blamed) m.error = message;
    if (blamed && !m.loaded) m.failed = true;
    double &toasted = bad || blamed ? m.errorToast : m.toastAt;
    if (gPrimed && realNow() - time < 5 && time - toasted > 8) {
      toasted = time;
      gNewToasts.push_back(bad || blamed ? m.name + " error: " + message.substr(0, 60) : m.name + ": working, no errors");
    }
  }
}

// entry = "Tag: pesan". Termasuk loader Levi, gagal load .so, dan crash.
bool fromPlugin(const std::string &entry, char level) {
  const std::string all = lower(entry), tag = tagOf(all);
  for (const auto &m : gPlugins)
    if (sameTag(tag, m.tag)) return true;
  for (const char *key : {"levi", "preload", "modloader"})
    if (tag.find(key) != std::string::npos) return true;
  if (all.find("dlopen failed") != std::string::npos || all.find("/mods/") != std::string::npos) return true;
  return rank(level) >= rank('E') && (tag == "linker" || tag == "libc" || tag == "debug" || tag == "androidruntime");
}

void readLog(const Settings &s) {
  char cmd[96];
  // tanpa --pid: proses lain milik aplikasi ini (dan sesi sebelum crash) ikut terbaca
  std::snprintf(cmd, sizeof(cmd), "logcat -d -v epoch 2>&1");
  FILE *pipe = popen(cmd, "r");
  if (!pipe) {
    gStatus = "cannot run logcat";
    return;
  }
  int total = 0;
  std::string other;
  if (!s.pause) gLog.clear();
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
    if (pid == getpid()) track(time, line + offset, level);
    if (s.pause || time <= gClearedAt || rank(level) < rank(s.level[0])) continue;
    if (s.source == 1 && (pid != getpid() || fromPlugin(line + offset, level))) continue;
    if (s.source == 2 && !fromPlugin(line + offset, level)) continue;
    std::string text = std::string(1, level) + " " + (line + offset);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (!s.filter.empty() && lower(text).find(lower(s.filter)) == std::string::npos) continue;
    gLog.push_back(std::move(text));
    if (gLog.size() > 300) gLog.pop_front();
  }
  pclose(pipe);
  gPrimed = true;
  if (s.pause) return;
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
  loadPlugins();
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
        for (auto &m : gPlugins) m.error.clear();
      }
    }
    if (s.enabled) {
      checkLoaded();
      readLog(s);
    }
    lock.lock();
    gViewLog = gLog;
    gViewOut = gOut;
    gViewStatus = gStatus;
    gViewPlugins = gPlugins;
    if (gPopup)
      for (auto &name : gNewToasts) gToasts.push_back(std::move(name));
    gNewToasts.clear();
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
char gQuery[5][100] = {}; // Logs, Script, Theme, Settings, Mods

bool match(const std::string &text, int page) {
  return !gQuery[page][0] || lower(text).find(lower(gQuery[page])) != std::string::npos;
}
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

// ---------- Liquid glass: gambar game di belakang jendela diburamkan lalu dibiaskan ----------
struct Pane {
  float x, y, w, h, radius, alpha, unit;
};
std::vector<Pane> gPanes; // hanya thread render
bool gGlass = true;
float gClarity = .5f;
struct GlassFx {
  GLuint blur = 0, pane = 0, vao = 0, fbo[3] = {}, tex[3] = {};
  int w = 0, h = 0;
  bool failed = false; // perangkat tidak mendukung: kembali ke warna padat
} gFx;
bool glassOn() { return gGlass && !gFx.failed; }

const char *kQuad = R"(#version 300 es
uniform vec4 uQuad;
void main() {
  vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);
  gl_Position = vec4(mix(uQuad.xy, uQuad.zw, p), 0, 1);
})";
const char *kBlur = R"(#version 300 es
precision mediump float;
uniform sampler2D uTex;
uniform vec2 uStep, uSize;
out vec4 o;
void main() {
  vec2 uv = gl_FragCoord.xy / uSize;
  vec3 c = texture(uTex, uv).rgb * .227;
  c += (texture(uTex, uv + uStep * 1.385).rgb + texture(uTex, uv - uStep * 1.385).rgb) * .316;
  c += (texture(uTex, uv + uStep * 3.231).rgb + texture(uTex, uv - uStep * 3.231).rgb) * .070;
  o = vec4(c, 1);
})";
const char *kPane = R"(#version 300 es
precision highp float;
uniform sampler2D uTex;
uniform vec2 uScreen;
uniform vec4 uRect, uStyle; // pusat+setengah ukuran; radius, alpha, tint, unit
uniform vec3 uColor;
out vec4 o;
float box(vec2 p) {
  vec2 q = abs(p) - uRect.zw + uStyle.x;
  return length(max(q, 0.)) + min(max(q.x, q.y), 0.) - uStyle.x;
}
void main() {
  vec2 p = gl_FragCoord.xy - uRect.xy;
  float d = box(p), u = uStyle.w;
  vec2 n = normalize(vec2(box(p + vec2(1, 0)) - box(p - vec2(1, 0)),
                          box(p + vec2(0, 1)) - box(p - vec2(0, 1))) + 1e-5);
  float edge = clamp(1. + d / (u * 1.4), 0., 1.);
  vec3 c = texture(uTex, (gl_FragCoord.xy - n * edge * edge * u * 2.2) / uScreen).rgb;
  c = mix(vec3(dot(c, vec3(.3, .59, .11))), c, 1.4);
  c = mix(c, uColor, uStyle.z);
  c += smoothstep(-2.5, -.5, d) * (.15 + .45 * abs(dot(n, vec2(-.6, .8)))) + edge * edge * .07;
  float inside = clamp(.5 - d, 0., 1.);
  float shadow = .35 * exp(-max(d, 0.) / (u * .6)) * (1. - inside);
  o = vec4(c * inside, inside + shadow) * uStyle.y;
})";

GLuint makeProgram(const char *fragment) {
  const GLuint program = glCreateProgram();
  const char *sources[] = {kQuad, fragment};
  const GLenum types[] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
  for (int i = 0; i < 2; ++i) {
    const GLuint shader = glCreateShader(types[i]);
    glShaderSource(shader, 1, &sources[i], nullptr);
    glCompileShader(shader);
    glAttachShader(program, shader);
    glDeleteShader(shader);
  }
  glLinkProgram(program);
  GLint ok = 0;
  glGetProgramiv(program, GL_LINK_STATUS, &ok);
  if (ok) return program;
  glDeleteProgram(program);
  return 0;
}

void drawGlass(int w, int h, const float *tintColor) {
  if (!glassOn() || gPanes.empty()) return;
  // state GL milik game disimpan dulu, dikembalikan di akhir
  GLint program, active, texture, sampler, vao, drawFbo, readFbo, view[4], blend[6];
  GLboolean mask[4], was[6];
  const GLenum caps[] = {GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST, GL_SCISSOR_TEST, GL_STENCIL_TEST, GL_RASTERIZER_DISCARD};
  const GLenum modes[] = {GL_BLEND_SRC_RGB,   GL_BLEND_DST_RGB,      GL_BLEND_SRC_ALPHA,
                          GL_BLEND_DST_ALPHA, GL_BLEND_EQUATION_RGB, GL_BLEND_EQUATION_ALPHA};
  glGetIntegerv(GL_CURRENT_PROGRAM, &program);
  glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
  glActiveTexture(GL_TEXTURE0);
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
  glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFbo);
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFbo);
  glGetIntegerv(GL_VIEWPORT, view);
  glGetBooleanv(GL_COLOR_WRITEMASK, mask);
  for (int i = 0; i < 6; ++i) glGetIntegerv(modes[i], &blend[i]);
  for (int i = 0; i < 6; ++i) was[i] = glIsEnabled(caps[i]), glDisable(caps[i]);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glBindSampler(0, 0);

  if (!gFx.vao) {
    glGenVertexArrays(1, &gFx.vao);
    gFx.blur = makeProgram(kBlur);
    gFx.pane = makeProgram(kPane);
  }
  const int sizes[3][2] = {{w / 2, h / 2}, {w / 4, h / 4}, {w / 4, h / 4}};
  if (w != gFx.w || h != gFx.h) {
    if (gFx.w) glDeleteTextures(3, gFx.tex), glDeleteFramebuffers(3, gFx.fbo);
    glGenTextures(3, gFx.tex);
    glGenFramebuffers(3, gFx.fbo);
    for (int i = 0; i < 3; ++i) {
      glBindTexture(GL_TEXTURE_2D, gFx.tex[i]);
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, sizes[i][0], sizes[i][1]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glBindFramebuffer(GL_FRAMEBUFFER, gFx.fbo[i]);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gFx.tex[i], 0);
    }
    gFx.w = w, gFx.h = h;
  }
  for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; ++i) {}
  // salin layar ke ukuran 1/2 lalu 1/4
  glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gFx.fbo[0]);
  glBlitFramebuffer(0, 0, w, h, 0, 0, w / 2, h / 2, GL_COLOR_BUFFER_BIT, GL_LINEAR);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, gFx.fbo[0]);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gFx.fbo[1]);
  glBlitFramebuffer(0, 0, w / 2, h / 2, 0, 0, w / 4, h / 4, GL_COLOR_BUFFER_BIT, GL_LINEAR);

  if (!gFx.blur || !gFx.pane || glGetError() != GL_NO_ERROR) {
    gFx.failed = true;
  } else {
    const auto uniform = [](GLuint id, const char *name) { return glGetUniformLocation(id, name); };
    glBindVertexArray(gFx.vao);
    glUseProgram(gFx.blur);
    glViewport(0, 0, w / 4, h / 4);
    glUniform4f(uniform(gFx.blur, "uQuad"), -1, -1, 1, 1);
    glUniform2f(uniform(gFx.blur, "uSize"), w / 4, h / 4);
    for (int pass = 0; pass < 4; ++pass) {
      glBindFramebuffer(GL_FRAMEBUFFER, gFx.fbo[1 + (pass + 1) % 2]);
      glBindTexture(GL_TEXTURE_2D, gFx.tex[1 + pass % 2]);
      glUniform2f(uniform(gFx.blur, "uStep"), pass % 2 ? 0 : 1.5f / (w / 4), pass % 2 ? 1.5f / (h / 4) : 0);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(gFx.pane);
    glBindTexture(GL_TEXTURE_2D, gFx.tex[1]);
    glUniform2f(uniform(gFx.pane, "uScreen"), w, h);
    glUniform3fv(uniform(gFx.pane, "uColor"), 1, tintColor);
    for (const Pane &p : gPanes) {
      const float m = p.unit * 2.5f, bottom = h - p.y - p.h;
      glUniform4f(uniform(gFx.pane, "uQuad"), (p.x - m) / w * 2 - 1, (bottom - m) / h * 2 - 1,
                  (p.x + p.w + m) / w * 2 - 1, (bottom + p.h + m) / h * 2 - 1);
      glUniform4f(uniform(gFx.pane, "uRect"), p.x + p.w / 2, bottom + p.h / 2, p.w / 2, p.h / 2);
      glUniform4f(uniform(gFx.pane, "uStyle"), p.radius, p.alpha, .82f - .47f * gClarity, p.unit);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
  }

  glUseProgram(program);
  glBindTexture(GL_TEXTURE_2D, texture);
  glBindSampler(0, sampler);
  glActiveTexture(active);
  glBindVertexArray(vao);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, drawFbo);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, readFbo);
  glViewport(view[0], view[1], view[2], view[3]);
  glColorMask(mask[0], mask[1], mask[2], mask[3]);
  glBlendFuncSeparate(blend[0], blend[1], blend[2], blend[3]);
  glBlendEquationSeparate(blend[4], blend[5]);
  for (int i = 0; i < 6; ++i)
    if (was[i]) glEnable(caps[i]);
    else glDisable(caps[i]);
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
ImVec4 gray() { return mix(theme().text, theme().card, gGlass ? .24f : .45f); }
ImVec4 fill() { return mix(theme().card, theme().text, .09f); }
float luma(const ImVec4 &c) { return c.x * .3f + c.y * .59f + c.z * .11f; }
ImVec4 inkOn(const ImVec4 &c) { return luma(c) > .6f ? ImVec4(0, 0, 0, 1) : ImVec4(1, 1, 1, 1); }
ImVec4 hsv(const float *v) {
  ImVec4 c(0, 0, 0, 1);
  ImGui::ColorConvertHSVtoRGB(v[0], v[1], v[2], c.x, c.y, c.z);
  return c;
}

// Permukaan kartu: padat, atau kaca tipis dengan kilau di tepi.
// lebar, tinggi, skala panel
float gSize[3] = {.68f, .9f, 1};
bool gSliding = false, gNested = false;
struct Anim {
  float t = 0, speed = 0, over = 0, overV = 0, grow = 0, growV = 0, hold = 0;
  bool held = false, grab = false, init = false;
};
std::unordered_map<ImGuiID, Anim> gAnim; // hanya thread render

void surface(ImDrawList *d, ImVec2 p, ImVec2 q, float rounding) {
  if (gNested) return;
  d->AddRectFilled(p, q, glassOn() ? col(theme().text, .08f) : col(theme().card), rounding);
  if (glassOn()) d->AddRect(p, q, col(theme().text, .18f), rounding, 0, 1.5f);
}

void frost(ImDrawList *d, ImVec2 p, ImVec2 q, float r, ImVec4 tint, float alpha) {
  if (!glassOn()) {
    d->AddRectFilled(p, q, col(tint, alpha < .5f ? alpha : 1), r);
    return;
  }
  d->AddRectFilled(p, q, col(tint, alpha), r);
  d->AddRectFilled(p, ImVec2(q.x, (p.y + q.y) / 2), col(ImVec4(1, 1, 1, 1), .07f), r, ImDrawFlags_RoundCornersTop);
  d->AddRect(p, q, col(theme().text, .32f), r, 0, 1.5f);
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
  if (glassOn()) c[ImGuiCol_WindowBg].w = 0;
  c[ImGuiCol_ChildBg] = c[ImGuiCol_ScrollbarBg] = c[ImGuiCol_Border] = ImVec4(0, 0, 0, 0);
  c[ImGuiCol_Text] = t.text;
  c[ImGuiCol_TextDisabled] = gray();
  c[ImGuiCol_FrameBg] = c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_FrameBgActive] =
      ImVec4(t.text.x, t.text.y, t.text.z, .08f);
  c[ImGuiCol_ScrollbarGrab] = c[ImGuiCol_ScrollbarGrabHovered] = fill();
  c[ImGuiCol_ScrollbarGrabActive] = t.accent;
  c[ImGuiCol_TextSelectedBg] = ImVec4(t.accent.x, t.accent.y, t.accent.z, .35f);
  c[ImGuiCol_ResizeGrip] = c[ImGuiCol_ResizeGripHovered] = c[ImGuiCol_ResizeGripActive] = ImVec4(0, 0, 0, 0);
}

void saveTheme() {
  if (FILE *file = std::fopen((gModDir + "/theme.txt").c_str(), "w")) {
    for (const auto &color : gHsv) std::fprintf(file, "%f %f %f ", color[0], color[1], color[2]);
    std::fprintf(file, "%d %f", gGlass ? 1 : 0, gClarity);
    std::fclose(file);
  }
}

// Logo: ikon aplikasi dengan tiga baris "log" yang bergerak.
void drawLogo(ImDrawList *d, ImVec2 p, float s) {
  const ImU32 back = col(theme().accent), ink = col(glassOn() ? theme().text : inkOn(theme().accent));
  if (glassOn()) frost(d, p, ImVec2(p.x + s, p.y + s), s * .24f, theme().accent, .2f);
  else d->AddRectFilled(p, ImVec2(p.x + s, p.y + s), back, s * 0.24f);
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
    frost(d, p, ImVec2(p.x + size.x, p.y + size.y), size.y / 2, accent, (kind ? .18f : .8f) * dim);
  centerText(d, p, size, col(kind ? accent : inkOn(accent), dim), label);
  return pressed;
}

float bounce(float &x, float &v, float target) {
  Spring s{x, v};
  s.to(target);
  v = s.v;
  return x = s.x;
}

// Switch iOS: bulatannya mengembang saat dipencet.
bool toggle(const char *id, bool on) {
  const ImVec2 p = ImGui::GetCursorScreenPos(), size(unit() * 2.6f, unit() * 1.55f);
  const bool pressed = tap(id, size);
  Anim &a = gAnim[ImGui::GetItemID()];
  if (!a.init) a.t = on, a.init = true;
  if (ImGui::IsItemActivated()) a.hold = .18f; // ketukan cepat tetap kelihatan
  a.hold = ImMax(a.hold - ImGui::GetIO().DeltaTime, 0.0f);
  approach(a.t, on ? 1.0f : 0.0f);
  const float g = bounce(a.grow, a.growV, ImGui::IsItemActive() || a.hold > 0 ? 1.0f : 0.0f);
  ImDrawList *d = ImGui::GetWindowDrawList();
  frost(d, p, ImVec2(p.x + size.x, p.y + size.y), size.y / 2, mix(theme().text, theme().accent, a.t), .2f + .6f * a.t);
  const float r = size.y / 2 - 3, big = r * (1 + .28f * g), wide = r * .5f * g;
  const float x = p.x + size.y / 2 + (size.x - size.y) * a.t - (a.t * 2 - 1) * wide, y = p.y + size.y / 2;
  d->AddRectFilled(ImVec2(x - big - wide, y - big), ImVec2(x + big + wide, y + big),
                   col(mix(gray(), inkOn(theme().accent), a.t)), big);
  return pressed;
}

// Segmented control dengan penanda yang meluncur.
bool segmented(const char *const *names, int count, int &current, Spring &thumb, float width) {
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const float height = unit() * 1.8f, part = width / count;
  bool changed = false;
  ImGui::PushID(names);
  ImDrawList *d = ImGui::GetWindowDrawList();
  d->AddRectFilled(p, ImVec2(p.x + width, p.y + height), col(theme().text, .08f), unit() * .55f);
  const float x = p.x + thumb.to(static_cast<float>(current)) * part;
  frost(d, ImVec2(x + 3, p.y + 3), ImVec2(x + part - 3, p.y + height - 3), unit() * .45f, theme().text, .2f);
  for (int i = 0; i < count; ++i) {
    ImGui::SetCursorScreenPos(ImVec2(p.x + part * i, p.y));
    if (tap(names[i], ImVec2(part, height))) current = i, changed = true;
    centerText(d, ImVec2(p.x + part * i, p.y), ImVec2(part, height), col(theme().text, current == i ? 1 : .7f), names[i]);
  }
  ImGui::SetCursorScreenPos(p);
  ImGui::Dummy(ImVec2(width, height));
  ImGui::PopID();
  return changed;
}

// Kartu membulat yang bisa digeser dengan jari, lengkap dengan luncuran (momentum).
void beginCard(const char *id, ImVec2 size) {
  const ImVec2 p = ImGui::GetCursorScreenPos();
  surface(ImGui::GetWindowDrawList(), p, ImVec2(p.x + size.x, p.y + size.y), unit() * .8f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(unit() * .7f, unit() * .6f));
  ImGui::BeginChild(id, size, ImGuiChildFlags_AlwaysUseWindowPadding,
                    ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
  ImGui::PopStyleVar();
}

// Gulir sentuh + scrollbar ala iOS: bisa ditarik, mengembang, dan memendek di ujung.
void endCard() {
  const ImGuiIO &io = ImGui::GetIO();
  Anim &a = gAnim[ImGui::GetID("bar")];
  const float u = unit(), max = ImGui::GetScrollMaxY(), dt = ImMin(io.DeltaTime, 1.0f / 30);
  const ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
  const float pad = u * .9f, track = ImMax(s.y - pad * 2, u);
  const float bar = ImMin(ImMax(track * s.y / (s.y + max), u * 2), track);
  if (ImGui::IsMouseClicked(0) && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
    a.held = true, a.speed = 0, a.grab = max > 0 && io.MousePos.x > p.x + s.x - u * 1.3f;
  if (!io.MouseDown[0] || gSliding) a.held = a.grab = false;
  float move = 0;
  if (a.grab) {
    move = io.MouseDelta.y * max / ImMax(track - bar, 1.0f);
  } else if (a.held) {
    if (ImGui::IsMouseDragging(0)) move = -io.MouseDelta.y, a.speed = ImLerp(a.speed, move / io.DeltaTime, .4f);
  } else if (ImFabs(a.speed) > 8) {
    move = a.speed * dt;
    a.speed *= std::exp(-3.5f * dt);
  } else {
    a.speed = 0;
  }
  // scroll = posisi frame ini, supaya batang tidak tertinggal satu frame dari jari
  float scroll = ImGui::GetScrollY();
  if (move != 0) {
    const float next = scroll + move;
    scroll = ImClamp(next, 0.0f, max);
    ImGui::SetScrollY(scroll);
    if (max > 0 && next != scroll) {
      const float push = a.grab ? io.MouseDelta.y : move;
      a.over = ImClamp(a.over + push, -track, track);
      if (!a.held) a.speed = 0;
    } else if (a.held) {
      a.over *= std::exp(-18 * dt);
    }
  }
  if (!a.held) a.over *= std::exp(-11 * dt);
  a.grow += ((a.grab ? 1.0f : 0.0f) - a.grow) * (1 - std::exp(-16 * dt));
  if (max > 0) {
    const float wide = u * (.16f + .3f * a.grow), room = bar * .55f;
    const float squeeze = room * (1 - 1 / (ImFabs(a.over) / room + 1)); // karet: makin ditarik makin berat
    const float len = ImMax(bar - squeeze, wide * 2);
    float y = p.y + pad + (track - len) * ImClamp(scroll / max, 0.0f, 1.0f);
    if (a.over > .5f) y = p.y + pad + track - len;
    if (a.over < -.5f) y = p.y + pad;
    const float right = p.x + s.x - u * .2f;
    ImDrawList *d = ImGui::GetWindowDrawList();
    d->PushClipRect(p, ImVec2(p.x + s.x, p.y + s.y), false);
    d->AddRectFilled(ImVec2(right - wide, y), ImVec2(right, y + len),
                     col(mix(gray(), theme().accent, a.grow), .55f + .35f * a.grow), wide / 2);
    d->PopClipRect();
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
  static const char *levels[] = {"All", "Debug", "Info", "Warn", "Error"};
  static const char *sources[] = {"All", "Game", "Plugins"};
  static Spring sourceThumb;
  static int source = 0;
  if (segmented(sources, 3, source, sourceThumb, width)) gSet.source = source;
  static Spring thumb;
  if (segmented(levels, 5, gLevel, thumb, width)) gSet.level = std::string(1, "VDIWE"[gLevel]);
  ImGui::Dummy(ImVec2(0, u * .1f));

  beginCard("log", ImVec2(width, ImMax(ImGui::GetContentRegionAvail().y - u * 3.0f, u * 5)));
  const bool bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 5.0f;
  const float speed = gAnim[ImGui::GetID("bar")].speed;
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
  ImDrawList *d = ImGui::GetWindowDrawList();
  d->AddText(ImVec2(bar.x + u * 3.1f, bar.y + u * .45f), col(theme().text), gSet.pause ? "Paused" : "Live");
  d->PushClipRect(bar, ImVec2(bar.x + width - u * 9, bar.y + u * 2), true);
  d->AddText(ImVec2(bar.x + u * 6.6f, bar.y + u * .45f), col(gray()), gViewStatus.c_str());
  d->PopClipRect();
  ImGui::SetCursorScreenPos(ImVec2(bar.x + width - u * 8.4f, bar.y));
  if (pill("Clear", u * 4, 2)) job("clear");
  ImGui::SameLine();
  if (pill("Save", u * 4, 1)) job("save");
}

// Ikon halaman Script. t: 0..1 sejak dipencet (1 = diam). 0 play, 1 file, 2 reset, 3 sampah, 4 kode, 5 terminal
void scriptIcon(ImDrawList *d, int icon, ImVec2 c, float s, ImU32 ink, float t) {
  const float wave = ImSin(t * IM_PI), w = s * .12f;
  const auto at = [&](float x, float y) { return ImVec2(c.x + x * s, c.y + y * s); };
  if (icon == 0) {
    d->AddTriangleFilled(at(-.25f + wave * .3f, -.38f), at(.4f + wave * .3f, 0), at(-.25f + wave * .3f, .38f), ink);
  } else if (icon == 1) {
    const float up = -wave * .25f;
    d->AddRect(at(-.3f, -.42f + up), at(.3f, .42f + up), ink, s * .1f, 0, w);
    for (int i = -1; i <= 1; ++i) d->AddLine(at(-.14f, i * .18f + up), at(.14f, i * .18f + up), ink, w * .8f);
  } else if (icon == 2) {
    const float turn = t * IM_PI * 2, end = turn + IM_PI * 1.55f;
    d->PathArcTo(c, s * .34f, turn, end, 20);
    d->PathStroke(ink, 0, w);
    d->AddCircleFilled(ImVec2(c.x + ImCos(end) * s * .34f, c.y + ImSin(end) * s * .34f), w * 1.3f, ink);
  } else if (icon == 3) {
    const float lift = wave * .22f;
    d->AddRect(at(-.27f, -.18f), at(.27f, .42f), ink, s * .08f, 0, w);
    d->AddLine(at(-.38f, -.28f - lift), at(.38f, -.28f - lift * 1.8f), ink, w);
    d->AddLine(at(-.12f, -.4f - lift * 1.2f), at(.12f, -.4f - lift * 1.6f), ink, w);
  } else if (icon == 4) {
    const float out = wave * .14f;
    const ImVec2 left[] = {at(-.2f - out, -.26f), at(-.45f - out, 0), at(-.2f - out, .26f)};
    const ImVec2 right[] = {at(.2f + out, -.26f), at(.45f + out, 0), at(.2f + out, .26f)};
    d->AddPolyline(left, 3, ink, 0, w);
    d->AddPolyline(right, 3, ink, 0, w);
    d->AddLine(at(.08f, -.32f), at(-.08f, .32f), ink, w);
  } else {
    const ImVec2 arrow[] = {at(-.38f, -.28f), at(-.08f, 0), at(-.38f, .28f)};
    d->AddPolyline(arrow, 3, ink, 0, w);
    if (ImFmod(static_cast<float>(ImGui::GetTime()), 1.0f) < .55f) d->AddLine(at(.04f, .28f), at(.4f, .28f), ink, w);
  }
}

bool scriptButton(const char *label, float width, int icon, bool filled) {
  const float u = unit();
  const ImVec2 p = ImGui::GetCursorScreenPos(), size(width, u * 2.1f), q(p.x + size.x, p.y + size.y);
  const bool pressed = tap(label, size);
  Anim &a = gAnim[ImGui::GetItemID()];
  if (!a.init) a.t = 1, a.init = true;
  if (pressed) a.t = 0;
  a.t = ImMin(a.t + ImGui::GetIO().DeltaTime / .55f, 1.0f);
  const float shrink = u * .12f * bounce(a.grow, a.growV, ImGui::IsItemActive() ? 1.0f : 0.0f);
  const ImVec4 &accent = theme().accent;
  ImDrawList *d = ImGui::GetWindowDrawList();
  frost(d, ImVec2(p.x + shrink, p.y + shrink), ImVec2(q.x - shrink, q.y - shrink), size.y / 2 - shrink, accent,
        filled ? .8f : .18f);
  const float ring = a.t * u * .35f; // riak setelah dipencet
  if (a.t < 1)
    d->AddRect(ImVec2(p.x - ring, p.y - ring), ImVec2(q.x + ring, q.y + ring), col(accent, 1 - a.t), size.y / 2 + ring, 0, 2);
  const ImU32 ink = col(filled ? inkOn(accent) : theme().text);
  const float start = p.x + (width - ImGui::CalcTextSize(label).x - u * 1.4f) / 2;
  scriptIcon(d, icon, ImVec2(start + u * .45f, p.y + size.y / 2), u, ink, a.t);
  d->AddText(ImVec2(start + u * 1.4f, p.y + (size.y - u) / 2), ink, label);
  return pressed;
}

void heading(const char *text, int icon, float t) {
  const float u = unit();
  const ImVec2 p = ImGui::GetCursorScreenPos();
  scriptIcon(ImGui::GetWindowDrawList(), icon, ImVec2(p.x + u * .55f, p.y + u * .5f), u, col(theme().accent), t);
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + u * 1.5f);
  ImGui::TextDisabled("%s", text);
}

void scriptPage() {
  const float u = unit(), width = ImGui::GetContentRegionAvail().x, dt = ImGui::GetIO().DeltaTime;
  static float ran = 1, appear = 1;
  static std::string seen;
  ran = ImMin(ran + dt / .55f, 1.0f);
  heading("Lua code", 4, ran);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(u * .7f, u * .6f));
  ImGui::InputTextMultiline("##code", gCode, sizeof(gCode), ImVec2(width, ImMax(ImGui::GetContentRegionAvail().y * .36f, u * 4)));
  ImGui::PopStyleVar();
  if (scriptButton("Run", u * 5, 0, true)) job("run"), ran = 0, seen.clear();
  ImGui::SameLine();
  if (scriptButton("Run file", u * 6.4f, 1, false)) job("file"), ran = 0, seen.clear();
  if (width > u * 27) ImGui::SameLine(width - u * 15);
  if (scriptButton("Reset Lua", u * 6.8f, 2, false)) job("reset");
  ImGui::SameLine();
  if (scriptButton("Clear output", u * 7.8f, 3, false)) job("clearout");
  heading("Output", 5, 1);
  beginCard("output", ImVec2(width, ImMax(ImGui::GetContentRegionAvail().y, u * 6)));
  if (gViewOut.empty()) ImGui::TextDisabled("Press Run to see results here.");
  const std::string newest = gViewOut.empty() ? "" : std::to_string(gViewOut.size()) + gViewOut.back();
  const bool fresh = newest != seen;
  if (fresh) seen = newest, appear = 0;
  appear = ImMin(appear + dt / .35f, 1.0f);
  const float ease = 1 - (1 - appear) * (1 - appear) * (1 - appear);
  for (size_t i = 0; i < gViewOut.size(); ++i) {
    const std::string &line = gViewOut[i];
    if (!match(line, 1)) continue;
    const bool error = line.rfind("error:", 0) == 0, last = i + 1 == gViewOut.size();
    const float show = last ? ease : 1;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList *d = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + u * .5f, p.y + u * .5f);
    if (error) {
      d->AddCircleFilled(c, u * .42f * show, col(rgb(0xFF453A)));
      d->AddLine(ImVec2(c.x, c.y - u * .2f), ImVec2(c.x, c.y + u * .05f), col(ImVec4(1, 1, 1, 1)), u * .1f);
      d->AddCircleFilled(ImVec2(c.x, c.y + u * .2f), u * .06f, col(ImVec4(1, 1, 1, 1)));
    } else {
      d->AddCircleFilled(c, u * .16f * show, col(theme().accent));
    }
    ImGui::SetCursorScreenPos(ImVec2(p.x + u * 1.4f + (1 - show) * u * 2, p.y));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * show);
    ImGui::TextWrapped("%s", line.c_str());
    ImGui::PopStyleVar();
  }
  if (fresh) ImGui::SetScrollHereY(1.0f);
  endCard();
}

// Knob slider: mengembang, melar mengikuti gerak jari, lalu jadi lensa bening.
void knob(ImDrawList *d, ImVec2 c, ImVec4 color) {
  Anim &a = gAnim[ImGui::GetItemID()];
  const bool active = ImGui::IsItemActive();
  const float u = unit(), g = bounce(a.grow, a.growV, active ? 1.0f : 0.0f);
  const float pull = active ? ImMin(ImFabs(ImGui::GetIO().MouseDelta.x) * .5f, u * .5f) : 0;
  a.speed += (pull - a.speed) * (1 - std::exp(-14 * ImGui::GetIO().DeltaTime));
  const float r = u * .62f * (1 + .32f * g), half = r + u * .25f * g + a.speed, tall = r - a.speed * .2f;
  const float see = ImClamp(g, 0.0f, 1.0f);
  const ImVec2 p(c.x - half, c.y - tall), q(c.x + half, c.y + tall);
  d->AddRectFilled(ImVec2(p.x, p.y + 4), ImVec2(q.x, q.y + 4), col(ImVec4(0, 0, 0, 1), .22f), tall);
  d->AddRectFilled(p, q, col(ImVec4(1, 1, 1, 1), 1 - .72f * see), tall);
  d->AddRect(p, q, col(ImVec4(1, 1, 1, 1), .5f + .5f * see), tall, 0, 2);
  d->AddCircleFilled(c, u * .34f * (1 - .3f * see), col(color));
}

// Slider warna: ubah satu komponen HSV, latarnya gradasi hasil tiap nilai.
void colorSlider(const char *name, float *color, int part) {
  const float u = unit(), width = ImGui::GetContentRegionAvail().x - u, h = u * .9f;
  ImGui::TextDisabled("%s", name);
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImGui::InvisibleButton(name, ImVec2(width, u * 1.4f));
  if (ImGui::IsItemActive()) {
    gSliding = true;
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
  knob(d, ImVec2(p.x + width * color[part], mid), hsv(color));
}

void glassRow(float width) {
  const float u = unit(), height = u * 2.6f;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImDrawList *d = ImGui::GetWindowDrawList();
  surface(d, p, ImVec2(p.x + width, p.y + height), u * .8f);
  d->AddText(ImVec2(p.x + u * .8f, p.y + u * .8f), col(theme().text), "Liquid Glass");
  ImGui::SetCursorScreenPos(ImVec2(p.x + u * 6.6f, p.y + u * .52f));
  if (toggle("glass", gGlass)) {
    gGlass = !gGlass;
    applyTheme();
    saveTheme();
  }
  if (gFx.failed) {
    d->AddText(ImVec2(p.x + u * 10.5f, p.y + u * .8f), col(gray()), "Not supported on this device");
  } else if (gGlass) {
    d->AddText(ImVec2(p.x + u * 10.5f, p.y + u * .8f), col(gray()), "Clarity");
    const float x = p.x + u * 14.5f, wide = width - u * 15.7f, mid = p.y + height / 2;
    ImGui::SetCursorScreenPos(ImVec2(x, p.y));
    ImGui::InvisibleButton("clarity", ImVec2(wide, height));
    if (ImGui::IsItemActive()) gSliding = true, gClarity = ImClamp((ImGui::GetIO().MousePos.x - x) / wide, 0.0f, 1.0f);
    if (ImGui::IsItemDeactivated()) saveTheme();
    d->AddRectFilled(ImVec2(x, mid - 4), ImVec2(x + wide, mid + 4), col(theme().text, .2f), 4);
    d->AddRectFilled(ImVec2(x, mid - 4), ImVec2(x + wide * gClarity, mid + 4), col(theme().accent), 4);
    knob(d, ImVec2(x + wide * gClarity, mid), theme().accent);
  }
  ImGui::SetCursorScreenPos(p);
  ImGui::Dummy(ImVec2(width, height));
}

void themePage() {
  const float u = unit(), width = ImGui::GetContentRegionAvail().x;
  const bool glassHit = match("liquid glass clarity", 2);
  const bool pickHit = match("accent background hue saturation brightness color", 2);
  const bool swatchHit = match("color palette white gray black red orange yellow green cyan blue purple", 2);
  if (!glassHit && !pickHit && !swatchHit) ImGui::TextDisabled("No results.");
  if (glassHit) glassRow(width);
  static const char *targets[] = {"Accent", "Background"};
  static Spring thumb;
  static int target = 0;
  if (pickHit) segmented(targets, 2, target, thumb, width);
  float *color = gHsv[target == 0 ? 1 : 0];

  if (pickHit) {
  const ImVec2 box = ImGui::GetCursorScreenPos();
  surface(ImGui::GetWindowDrawList(), box, ImVec2(box.x + width, box.y + u * 10.2f), u * .8f);
  ImGui::SetCursorScreenPos(ImVec2(box.x + u, box.y + u * .6f));
  ImGui::BeginGroup();
  colorSlider("Hue", color, 0);
  colorSlider("Saturation", color, 1);
  colorSlider("Brightness", color, 2);
  ImGui::EndGroup();
  ImGui::SetCursorScreenPos(box);
  ImGui::Dummy(ImVec2(width, u * 10.2f));
  }

  const int quick[] = {0xFFFFFF, 0x8E8E93, 0x000000, 0xFF453A, 0xFF9F0A, 0xFFD60A, 0x30D158, 0x40C8E0, 0x0A84FF, 0xBF5AF2};
  const float cell = width / 10;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  for (int i = 0; swatchHit && i < 10; ++i) {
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
}

void saveSize() {
  if (FILE *file = std::fopen((gModDir + "/size.txt").c_str(), "w")) {
    std::fprintf(file, "%f %f %f", gSize[0], gSize[1], gSize[2]);
    std::fclose(file);
  }
}

bool gEdit = false;

void settingsPage() {
  const float u = unit();
  const bool panelHit = match("panel size width height edit resize", 3), uiHit = match("ui size scale zoom", 3);
  if (!panelHit && !uiHit) ImGui::TextDisabled("No results.");
  if (panelHit) {
    ImGui::TextDisabled("Panel size");
    if (pill("Edit panel", u * 8, 0)) gEdit = true;
    ImGui::Dummy(ImVec2(0, u * .5f));
  }
  if (!uiHit) return;
  ImGui::TextDisabled("UI size  %d%%", static_cast<int>(gSize[2] * 100 + .5f));
  if (pill("-", u * 4, 1)) gSize[2] = ImMax(gSize[2] - .05f, .8f), saveSize();
  ImGui::SameLine();
  if (pill("+", u * 4, 1)) gSize[2] = ImMin(gSize[2] + .05f, 1.2f), saveSize();
}

// Mode edit: tarik pegangan untuk mengubah bentuk panel.
void editPanel(ImVec2 p, ImVec2 size, float side, float head, float w, float h) {
  const float u = unit();
  ImDrawList *d = ImGui::GetWindowDrawList();
  d->AddRect(ImVec2(p.x + 3, p.y + 3), ImVec2(p.x + size.x - 3, p.y + size.y - 3), col(theme().accent),
             ImGui::GetStyle().WindowRounding, 0, u * .14f);
  const auto handle = [&](const char *id, ImVec2 c, ImVec2 half, bool x, bool y) {
    ImGui::SetCursorScreenPos(ImVec2(c.x - half.x - u * .5f, c.y - half.y - u * .5f));
    ImGui::InvisibleButton(id, ImVec2(half.x * 2 + u, half.y * 2 + u));
    const bool active = ImGui::IsItemActive();
    if (active && x) gSize[0] = ImClamp(gSize[0] + ImGui::GetIO().MouseDelta.x / w, .55f, .95f);
    if (active && y) gSize[1] = ImClamp(gSize[1] + ImGui::GetIO().MouseDelta.y / h, .6f, 1.0f);
    if (ImGui::IsItemDeactivated()) saveSize();
    const float g = active ? u * .15f : 0;
    frost(d, ImVec2(c.x - half.x - g, c.y - half.y - g), ImVec2(c.x + half.x + g, c.y + half.y + g),
          ImMin(half.x, half.y) + g, theme().accent, .9f);
  };
  handle("right", ImVec2(p.x + size.x - u * .7f, p.y + size.y / 2), ImVec2(u * .3f, u * 2), true, false);
  handle("bottom", ImVec2(p.x + size.x / 2, p.y + size.y - u * .7f), ImVec2(u * 2, u * .3f), false, true);
  handle("corner", ImVec2(p.x + size.x - u * 1.2f, p.y + size.y - u * 1.2f), ImVec2(u * .75f, u * .75f), true, true);
  ImGui::SetCursorScreenPos(ImVec2(p.x + side + u * 1.5f, p.y + head + u));
  ImGui::Text("Drag the handles to resize");
  ImGui::SetCursorScreenPos(ImVec2(p.x + side + u * 1.5f, p.y + head + u * 2.8f));
  if (pill("Done", u * 6, 0)) gEdit = false;
}

// Tombol reset berupa ikon: berubah warna dan berputar saat dipencet.
bool resetIcon(ImVec2 c) {
  static float spin = 1;
  const float u = unit();
  ImGui::SetCursorScreenPos(ImVec2(c.x - u, c.y - u));
  const bool pressed = tap("reset", ImVec2(u * 2, u * 2));
  const bool active = ImGui::IsItemActive();
  if (pressed) spin = 0;
  spin = ImMin(spin + ImGui::GetIO().DeltaTime / .6f, 1.0f);
  const float hot = active ? 1.0f : 1 - spin, left = 1 - spin;
  const float turn = (1 - left * left * left) * IM_PI * 2, r = u * .36f;
  const ImVec4 back = mix(fill(), theme().accent, hot), ink = mix(theme().text, inkOn(theme().accent), hot);
  ImDrawList *d = ImGui::GetWindowDrawList();
  const float size = u * (active ? .9f : 1);
  frost(d, ImVec2(c.x - size, c.y - size), ImVec2(c.x + size, c.y + size), size, back, glassOn() ? .2f + .6f * hot : 1);
  const float end = turn + IM_PI * 1.6f;
  d->PathArcTo(c, r, turn, end, 24);
  d->PathStroke(col(ink), 0, u * .12f);
  const ImVec2 out(ImCos(end), ImSin(end)), tip(c.x + out.x * r, c.y + out.y * r);
  const float k = u * .2f;
  d->AddTriangleFilled(ImVec2(tip.x + out.x * k, tip.y + out.y * k), ImVec2(tip.x - out.x * k, tip.y - out.y * k),
                       ImVec2(tip.x - out.y * k * 1.5f, tip.y + out.x * k * 1.5f), col(ink));
  return pressed;
}

// hijau berdenyut = baru saja nulis log
void modsPage() {
  const float u = unit(), width = ImGui::GetContentRegionAvail().x - u * .4f;
  ImDrawList *d = ImGui::GetWindowDrawList();
  const ImVec2 top = ImGui::GetCursorScreenPos();
  d->AddText(ImVec2(top.x + u * .2f, top.y + u * .3f), col(theme().text), "Popup when a mod is active");
  ImGui::SetCursorScreenPos(ImVec2(top.x + width - u * 2.8f, top.y));
  if (toggle("popup", gPopup)) gPopup = !gPopup;
  if (gViewPlugins.empty()) ImGui::TextDisabled("No mods found.");
  const double now = realNow();
  for (const auto &m : gViewPlugins) {
    const bool active = m.seen > 0 && now - m.seen < 3, wrong = m.failed || !m.error.empty();
    const std::string about = m.about.empty() ? "No description from this mod" : m.about;
    const std::string status = wrong ? "Error: " + (m.error.empty() ? std::string("failed to load") : m.error)
                               : active   ? "Working, no errors"
                               : m.loaded ? "Loaded, no errors"
                               : m.needle.empty() ? "Status unknown"
                                                  : "Not loaded";
    if (!match(m.name + " " + about + " " + status, 4)) continue;
    const float wrap = width - u * 2.6f;
    const float aboutH = ImGui::CalcTextSize(about.c_str(), nullptr, false, wrap).y;
    const float statusH = ImGui::CalcTextSize(status.c_str(), nullptr, false, wrap).y;
    const float height = u * 2.9f + aboutH + statusH;
    const ImVec2 p = ImGui::GetCursorScreenPos(), q(p.x + width, p.y + height);
    d->AddRectFilled(p, q, col(theme().text, .07f), u * .8f);
    const ImVec2 dot(p.x + u, p.y + u * 1.1f);
    const ImVec4 green = rgb(0x30D158), red = rgb(0xFF453A);
    const ImVec4 color = wrong ? red : active ? green : m.loaded ? theme().text : gray();
    if (active) d->AddCircleFilled(dot, u * (.45f + .15f * ImSin(static_cast<float>(ImGui::GetTime()) * 8)), col(color, .3f));
    d->AddCircleFilled(dot, u * .28f, col(color));
    const ImVec2 at(p.x + u * 1.9f, p.y + u * .6f);
    d->AddText(at, col(theme().text), m.name.c_str());
    ImFont *font = ImGui::GetFont();
    d->AddText(font, u, ImVec2(at.x, at.y + u * 1.4f), col(gray()), about.c_str(), nullptr, wrap);
    d->AddText(font, u, ImVec2(at.x, at.y + u * 1.7f + aboutH), col(wrong ? red : active || m.loaded ? green : gray()), status.c_str(), nullptr, wrap);
    ImGui::Dummy(ImVec2(width, height));
  }
}

// Popup di atas layar, tetap muncul walau panel ditutup. Dipanggil saat gMutex terkunci.
void drawToast(float w) {
  static std::string name;
  static float left = 0;
  static Spring drop;
  if (!gPopup) gToasts.clear();
  if (left <= 0 && !gToasts.empty()) name = gToasts.front(), gToasts.pop_front(), left = 3.5f;
  left -= ImGui::GetIO().DeltaTime;
  const float show = drop.to(left > 0 ? 1.0f : 0.0f);
  if (name.empty() || show < .02f) return;
  const float u = unit(), wide = ImGui::CalcTextSize(name.c_str()).x + u * 3, high = u * 2.2f;
  const ImVec2 p((w - wide) / 2, -high + (high + u) * show);
  ImDrawList *d = ImGui::GetForegroundDrawList();
  if (glassOn()) gPanes.push_back({p.x, p.y, wide, high, high / 2, 1, u});
  frost(d, p, ImVec2(p.x + wide, p.y + high), high / 2, glassOn() ? theme().text : theme().card, glassOn() ? .08f : 1);
  d->AddCircleFilled(ImVec2(p.x + u, p.y + high / 2), u * .28f, col(rgb(name.find(" error: ") == std::string::npos ? 0x30D158 : 0xFF453A)));
  d->AddText(ImVec2(p.x + u * 1.8f, p.y + (high - u) / 2), col(theme().text), name.c_str());
}

// Ikon menu: kotak membulat ala Pengaturan iOS, warnanya ikut tema.
void drawIcon(ImDrawList *d, int icon, ImVec2 p, float s, bool selected) {
  const ImVec2 c(p.x + s / 2, p.y + s / 2);
  const bool solid = selected && !glassOn();
  const ImVec4 back = solid ? inkOn(theme().accent) : selected ? theme().accent : fill();
  const ImU32 ink = col(solid ? theme().accent : selected ? inkOn(theme().accent) : theme().text);
  const float t = s * .085f;
  const auto at = [&](float x, float y) { return ImVec2(c.x + x * s, c.y + y * s); };
  d->AddRectFilled(p, ImVec2(p.x + s, p.y + s), selected || !glassOn() ? col(back) : col(theme().text, .12f), s * .26f);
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
  } else if (icon == 3) {
    for (int i = -1; i <= 1; i += 2) {
      d->AddLine(at(-.28f, i * .13f), at(.28f, i * .13f), ink, t);
      d->AddCircleFilled(at(i * .11f, i * .13f), t * 1.2f, ink);
    }
  } else if (icon == 4) {
    for (int i = 0; i < 4; ++i) {
      const float x = i % 2 ? .03f : -.25f, y = i / 2 ? .03f : -.25f;
      d->AddRectFilled(at(x, y), at(x + .22f, y + .22f), ink, s * .05f);
    }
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
  if (glassOn())
    gPanes.push_back({p.x + pad + shrink, p.y + pad + shrink, size - shrink * 2, size - shrink * 2,
                      (size - shrink * 2) * .24f, 1, unit()});
  drawLogo(ImGui::GetWindowDrawList(), ImVec2(p.x + pad + shrink, p.y + pad + shrink), size - shrink * 2);
  addRect(rects);
  ImGui::End();
  ImGui::PopStyleVar();
}

// Tombol cari di header: dipencet akan melebar ke kiri dan berganti warna.
float searchPill(ImVec2 right, float maxWidth, int page) {
  char (&query)[100] = gQuery[page];
  static int shown = 0;
  static Spring grow;
  static bool open = false, focus = false;
  if (shown != page) shown = page, open = query[0] != 0, focus = false;
  if (query[0]) open = true;
  const float u = unit(), h = u * 2;
  const float width = h + (ImMax(maxWidth, h) - h) * ImClamp(grow.to(open ? 1.0f : 0.0f), 0.0f, 1.03f);
  const ImVec2 p(right.x - width, right.y - h / 2), q(right.x, right.y + h / 2);
  const ImVec4 back = open ? theme().accent : fill(), ink = open ? inkOn(theme().accent) : theme().text;
  ImDrawList *d = ImGui::GetWindowDrawList();
  frost(d, p, q, h / 2, open ? theme().accent : theme().text, open ? .8f : .12f);
  const ImVec2 c(p.x + h * .46f, p.y + h * .46f);
  d->AddCircle(c, u * .32f, col(ink), 0, u * .11f);
  d->AddLine(ImVec2(c.x + u * .23f, c.y + u * .23f), ImVec2(c.x + u * .5f, c.y + u * .5f), col(ink), u * .11f);
  if (open && width > u * 7) {
    ImGui::SetCursorScreenPos(ImVec2(p.x + h, p.y));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, (h - u) / 2));
    for (int slot : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive})
      ImGui::PushStyleColor(slot, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, ink);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, mix(ink, back, .35f));
    ImGui::SetNextItemWidth(width - h * 2);
    if (focus) ImGui::SetKeyboardFocusHere(), focus = false;
    if (ImGui::InputTextWithHint(("##search" + std::to_string(page)).c_str(), "Search", query, sizeof(query)) && page == 0)
      gSet.filter = query;
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar();
    // silang: hapus pencarian lalu menciut lagi
    ImGui::SetCursorScreenPos(ImVec2(q.x - h, p.y));
    if (tap("closeSearch", ImVec2(h, h))) {
      query[0] = 0;
      if (page == 0) gSet.filter.clear();
      open = false;
    }
    const ImVec2 x(q.x - h / 2, right.y);
    const float r = u * .22f;
    d->AddLine(ImVec2(x.x - r, x.y - r), ImVec2(x.x + r, x.y + r), col(ink), u * .11f);
    d->AddLine(ImVec2(x.x + r, x.y - r), ImVec2(x.x - r, x.y + r), col(ink), u * .11f);
  }
  if (!open) {
    ImGui::SetCursorScreenPos(p);
    if (tap("openSearch", ImVec2(width, h))) open = focus = true;
  }
  return p.x;
}

void mainWindow(float w, float h, float anim, std::vector<ImVec4> &rects) {
  static ImVec2 position(-1, -1);
  static int current = 0;
  static Spring marker, slide{1, 0};
  if (position.x < 0) position = ImVec2(w * 0.17f, h * 0.05f);
  const float alpha = ImClamp(anim, 0.0f, 1.0f);
  ImGui::SetNextWindowPos(ImVec2(position.x, position.y + (1.0f - anim) * h * 0.12f));
  static Spring wide{gSize[0]}, tall{gSize[1]};
  const ImVec2 want(ImMin(ImMax(w * wide.to(gSize[0]), ImGui::GetFontSize() * 26), w), ImMin(ImMax(h * tall.to(gSize[1]), ImGui::GetFontSize() * 17), h));
  // hanya saat ukuran berubah: jaga panel tetap di dalam layar
  if (ImFabs(wide.v) > .001f || ImFabs(tall.v) > .001f) {
    position.x = ImClamp(position.x, 0.0f, ImMax(w - want.x, 0.0f));
    position.y = ImClamp(position.y, 0.0f, ImMax(h - want.y, 0.0f));
  }
  gSliding = false;
  if (gEdit) wide = Spring{gSize[0]}, tall = Spring{gSize[1]};
  ImGui::SetNextWindowSize(want);
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::Begin("##logdeck", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar);
  if (gOpen) addRect(rects);

  const float u = unit(), side = u * 8.4f, top = u * 3.4f, head = u * 4.1f, row = u * 2.4f, gap = u * .25f;
  const ImVec2 p = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
  const float rounding = ImGui::GetStyle().WindowRounding;
  // bayangan lembut di belakang jendela
  if (glassOn()) gPanes.push_back({p.x, p.y, size.x, size.y, rounding, alpha, u});
  for (int i = 1; i <= 8 && !glassOn(); ++i) {
    const float g = u * .12f * i;
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(p.x - g, p.y - g + u * .3f), ImVec2(p.x + size.x + g, p.y + size.y + g + u * .3f),
                                                  col(ImVec4(0, 0, 0, 1), .045f), rounding + g);
  }
  ImDrawList *d = ImGui::GetWindowDrawList();
  surface(d, ImVec2(p.x + u * .55f, p.y + u * .55f), ImVec2(p.x + side, p.y + size.y - u * .6f), u * .9f);

  const auto move = [&](const char *id, ImVec2 at, ImVec2 area) {
    ImGui::SetCursorScreenPos(at);
    ImGui::InvisibleButton(id, area);
    if (ImGui::IsItemActive()) {
      position.x = ImClamp(position.x + ImGui::GetIO().MouseDelta.x, 0.0f, w * 0.8f);
      position.y = ImClamp(position.y + ImGui::GetIO().MouseDelta.y, 0.0f, h * 0.8f);
    }
  };
  move("drag1", p, ImVec2(side, top));
  drawLogo(d, ImVec2(p.x + u * 1.25f, p.y + u * 1.2f), u * 1.7f);
  boldText(d, ImGui::GetFont(), u, ImVec2(p.x + u * 3.45f, p.y + u * 1.55f), col(theme().text), "LogDeck");

  // menu samping
  const char *names[] = {"Logs", "Script", "Theme", "Settings", "Mods"};
  const float y = p.y + top + marker.to(static_cast<float>(current)) * (row + gap);
  frost(d, ImVec2(p.x + u * .85f, y), ImVec2(p.x + side - u * .3f, y + row), u * .65f, theme().accent, .28f);
  for (int i = 0; i < 5; ++i) {
    const ImVec2 at(p.x + u * .85f, p.y + top + i * (row + gap));
    ImGui::SetCursorScreenPos(at);
    if (tap(names[i], ImVec2(side - u * 1.15f, row)) && current != i) current = i, slide = Spring{}, gEdit = false;
    drawIcon(d, i, ImVec2(at.x + u * .4f, at.y + (row - u * 1.6f) / 2), u * 1.6f, i == current);
    d->AddText(ImVec2(at.x + u * 2.5f, at.y + (row - u) / 2), col(i == current && !glassOn() ? inkOn(theme().accent) : theme().text), names[i]);
  }

  // toolbar atas: judul, cari / reset, tombol tutup
  surface(d, ImVec2(p.x + side + u * .6f, p.y + u * .55f), ImVec2(p.x + size.x - u * .6f, p.y + u * 3.55f), u * .9f);
  ImFont *big = gBig ? gBig : ImGui::GetFont();
  const float titleEnd = p.x + side + u * 1.4f + big->CalcTextSizeA(u * 1.55f, FLT_MAX, 0, names[current]).x;
  const ImVec2 c(p.x + size.x - u * 2.0f, p.y + u * 2.05f), right(c.x - u * 1.4f, c.y);
  // search bergeser memberi tempat untuk tombol reset, lalu balik lagi
  static Spring shift;
  const bool extra = current == 2 || current == 3;
  const float slid = shift.to(extra ? 1.0f : 0.0f);
  if (extra || slid > .05f) {
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * ImClamp(slid, 0.0f, 1.0f));
    if (resetIcon(ImVec2(right.x - u, c.y)) && extra) {
      if (current == 2) {
        const float base[2][3] = {{0, 0, 0}, {0, 0, 1}};
        std::memcpy(gHsv, base, sizeof(gHsv));
        applyTheme();
        saveTheme();
      } else {
        const float base[3] = {.68f, .9f, 1};
        std::memcpy(gSize, base, sizeof(gSize));
        saveSize();
      }
    }
    ImGui::PopStyleVar();
  }
  float left;
  {
    const float edge = right.x - u * 2.4f * slid;
    const float fit = edge - titleEnd - u; // sempit: kotak cari boleh menutupi judul
    std::lock_guard<std::mutex> lock(gMutex);
    left = searchPill(ImVec2(edge, c.y), fit >= u * 9 ? ImMin(u * 18, fit) : edge - (p.x + side + u * 1.4f), current);
  }
  move("drag2", ImVec2(p.x + side, p.y), ImVec2(ImMax(left - p.x - side, u), head));
  const float seen = ImClamp((left - titleEnd) / u + 1, 0.0f, 1.0f); // judul memudar, tidak hilang mendadak
  boldText(d, big, u * 1.55f, ImVec2(p.x + side + u * 1.4f, p.y + u * 1.27f), col(theme().text, seen), names[current]);
  ImGui::SetCursorScreenPos(ImVec2(c.x - u, c.y - u));
  if (tap("close", ImVec2(u * 2, u * 2))) gOpen = false;
  frost(d, ImVec2(c.x - u, c.y - u), ImVec2(c.x + u, c.y + u), u, theme().text, ImGui::IsItemActive() ? .3f : .12f);
  const float r = u * .32f;
  d->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col(gray()), u * .11f);
  d->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x - r, c.y + r), col(gray()), u * .11f);

  // halaman: meluncur masuk dari kanan sambil memudar
  const float t = slide.to(1);
  ImGui::SetCursorScreenPos(ImVec2(p.x + side + u * .6f + (1 - t) * u * 5, p.y + head));
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha * ImClamp(t, 0.0f, 1.0f));
  ImGui::PushID(current);
  if (gEdit) {
    editPanel(p, size, side, head, w, h);
  } else {
  // latar panel sama seperti toolbar atas
  beginCard("page", ImVec2(size.x - side - u * 1.2f, size.y - head - u * .6f));
  gNested = true;
  {
    std::lock_guard<std::mutex> lock(gMutex);
    if (current == 0) logPage();
    if (current == 1) scriptPage();
    if (current == 2) themePage();
    if (current == 3) settingsPage();
    if (current == 4) modsPage();
  }
  gNested = false;
  endCard();
  }
  ImGui::PopID();
  ImGui::PopStyleVar();
  ImGui::End();
  ImGui::PopStyleVar(2);
}

void buildUi(float w, float h) {
  std::vector<ImVec4> rects;
  gPanes.clear();
  logoButton(w, h, rects);
  static Spring anim;
  const float a = anim.to(gOpen ? 1.0f : 0.0f);
  if (gOpen || a > 0.02f) mainWindow(w, h, ImMax(a, 0.01f), rects);
  std::lock_guard<std::mutex> lock(gMutex);
  drawToast(w);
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
  io.ConfigDebugHighlightIdConflicts = false;
  ImGuiStyle &style = ImGui::GetStyle();
  style.WindowRounding = size * 1.2f;
  style.FrameRounding = style.ChildRounding = size * .7f;
  style.WindowBorderSize = style.ChildBorderSize = style.FrameBorderSize = 0;
  style.ItemSpacing = ImVec2(size * .4f, size * .4f);
  style.ScrollbarSize = size * .25f;
  if (FILE *file = std::fopen((gModDir + "/theme.txt").c_str(), "r")) {
    float v[8] = {};
    const int n = std::fscanf(file, "%f %f %f %f %f %f %f %f", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7);
    if (n >= 6 && std::all_of(v, v + 8, [](float x) { return x >= 0 && x <= 1; })) {
      std::memcpy(gHsv, v, sizeof(gHsv));
      if (n == 8) gGlass = v[6] > .5f, gClarity = v[7];
    }
    std::fclose(file);
  }
  if (FILE *file = std::fopen((gModDir + "/size.txt").c_str(), "r")) {
    float v[3] = {};
    if (std::fscanf(file, "%f %f %f", v, v + 1, v + 2) == 3 &&
        std::all_of(v, v + 3, [](float x) { return x >= .5f && x <= 1.2f; })) {
      std::memcpy(gSize, v, sizeof(gSize));
    }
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
    gFx = GlassFx{}; // objek GL lama ikut hilang bersama konteksnya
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
  io.FontGlobalScale = gSize[2];
  ImGui_ImplOpenGL3_NewFrame();
  ImGui::NewFrame();
  buildUi(io.DisplaySize.x, io.DisplaySize.y);
  ImGui::Render();
  GLint framebuffer = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  const bool glass = glassOn();
  drawGlass(w, h, &theme().bg.x);
  if (glass && gFx.failed) applyTheme(); // mulai frame berikutnya pakai warna padat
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
