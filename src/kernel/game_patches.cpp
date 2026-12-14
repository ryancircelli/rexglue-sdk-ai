/**
 * @file        system/game_patches.cpp
 * @brief       Xenia-canary style game patch files: parse, match, classify, apply/revert, persist
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * Behaviour matched to xenia-canary 352b876 (src/xenia/patcher, kernel/user_module.cc), read for behaviour only:
 *  - file name ^[0-9A-Fa-f]{8}.*\.patch\.toml$; title_name, title_id (hex string) and hash (hex string or array of
 *    them) are required, else the file is skipped.
 *  - per [[patch]]: name, desc, author, is_enabled (default false); writes are read per type in the order
 *    array, be16, be32, be64, be8, f32, f64, string, u16string; a malformed write stops reading that patch's
 *    remaining writes (the ones read so far stay).
 *  - be8 stores the low byte; be16/32/64 big-endian; f32/f64 accept float or integer values, big-endian;
 *    string = the UTF-8 bytes, no terminator; u16string = UTF-16 in HOST (little-endian) order, no terminator
 *    (that is what canary writes, so files tested there expect it); array = hex digits, optional 0x.
 *  - module hash: XXH3-64 over [base + first_code_descriptor_index * page_size,
 *    base + (last_code_descriptor_index + 1) * page_size) — descriptor INDEX times page size, not the descriptors'
 *    page counts — after imports are set up: canary has rewritten every import thunk to `sc 2; blr; nop; nop`,
 *    so we hash a copy with the same stubs.
 */

#include <rex/kernel/game_patches.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <sstream>
#include <unistd.h>

#include <format>
#include <toml++/toml.hpp>
#include <xxhash.h>

#include <rex/filesystem/xex.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/module.h>
#include <rex/logging/log_category.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

namespace rex::patches {

namespace {

bool IsHex(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
int HexVal(char c) {
  return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
}

std::optional<uint64_t> ParseHex64(std::string_view s) {
  if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s.remove_prefix(2);
  if (s.empty() || s.size() > 16) return std::nullopt;
  uint64_t v = 0;
  for (char c : s) {
    if (!IsHex(c)) return std::nullopt;
    v = (v << 4) | uint64_t(HexVal(c));
  }
  return v;
}

template <typename T>
void PushBE(std::vector<uint8_t>& out, T v) {
  for (int i = int(sizeof(T)) - 1; i >= 0; --i) out.push_back(uint8_t(uint64_t(v) >> (i * 8)));
}

// UTF-8 to UTF-16 code units (invalid bytes become U+FFFD).
std::u16string Utf16(std::string_view s) {
  std::u16string out;
  for (size_t i = 0; i < s.size();) {
    uint8_t c = uint8_t(s[i]);
    uint32_t cp = 0xFFFD;
    size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    if (n == 1) {
      cp = c;
    } else if (n && i + n <= s.size()) {
      cp = c & (0x7F >> n);
      for (size_t k = 1; k < n; ++k) cp = (cp << 6) | (uint8_t(s[i + k]) & 0x3F);
    } else {
      n = 1;
    }
    i += n;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      out.push_back(char16_t(0xD800 + (cp >> 10)));
      out.push_back(char16_t(0xDC00 + (cp & 0x3FF)));
    } else {
      out.push_back(char16_t(cp));
    }
  }
  return out;
}

// One write type of one patch. False = malformed (stop reading this patch's writes).
bool ReadWrites(const toml::table& patch, std::string_view type, Patch& out) {
  const auto* list = patch.get_as<toml::array>(type);
  if (!list) return true;
  for (const auto& node : *list) {
    const auto* t = node.as_table();
    if (!t) continue;
    const auto addr = t->get_as<int64_t>("address");
    const toml::node* value = t->get("value");
    if (!addr || !value) {
      out.parse_error = std::format("{} write without {}", type, addr ? "value" : "integer address");
      return false;
    }
    Write w;
    w.address = uint32_t(addr->get());
    auto ival = value->value_exact<int64_t>();
    auto sval = value->value_exact<std::string>();
    if (type.starts_with("be") && !ival) {
      out.parse_error = std::format("{} value at {:08X} is not an integer", type, w.address);
      return false;
    }
    if ((type == "string" || type == "u16string" || type == "array") && !sval) {
      out.parse_error = std::format("{} value at {:08X} is not a string", type, w.address);
      return false;
    }
    double fval = value->is_floating_point() ? value->as_floating_point()->get()
                  : value->is_integer()      ? double(value->as_integer()->get())
                                             : 0.0;
    if (type == "be8") {
      w.bytes.push_back(uint8_t(*ival));
    } else if (type == "be16") {
      PushBE(w.bytes, uint16_t(*ival));
    } else if (type == "be32") {
      PushBE(w.bytes, uint32_t(*ival));
    } else if (type == "be64") {
      PushBE(w.bytes, uint64_t(*ival));
    } else if (type == "f32") {
      float f = float(fval);
      uint32_t u;
      std::memcpy(&u, &f, 4);
      PushBE(w.bytes, u);
    } else if (type == "f64") {
      uint64_t u;
      std::memcpy(&u, &fval, 8);
      PushBE(w.bytes, u);
    } else if (type == "string") {
      w.bytes.assign(sval->begin(), sval->end());
    } else if (type == "u16string") {
      for (char16_t c : Utf16(*sval)) {
        w.bytes.push_back(uint8_t(c));  // host (little-endian) order, as canary writes it
        w.bytes.push_back(uint8_t(c >> 8));
      }
    } else {  // array
      std::string_view h = *sval;
      if (h.size() > 2 && h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) h.remove_prefix(2);
      if (h.size() % 2 || !std::all_of(h.begin(), h.end(), IsHex)) {
        out.parse_error = std::format("array value at {:08X} is not hex bytes", w.address);
        return false;
      }
      for (size_t i = 0; i < h.size(); i += 2) w.bytes.push_back(uint8_t(HexVal(h[i]) << 4 | HexVal(h[i + 1])));
    }
    out.writes.push_back(std::move(w));
  }
  return true;
}

// ---- runtime state ----------------------------------------------------------

struct CodeRange {
  uint32_t begin, end;
};

struct Module {
  std::string name;
  uint32_t title_id = 0;
  uint64_t hash = 0;
  std::vector<CodeRange> code;
};

struct Live {
  size_t module = 0;  // index into modules (matched files only)
  const File* file = nullptr;
  const Patch* patch = nullptr;
  bool matched = false;
  Kind kind = Kind::kData;
  std::atomic<bool>* flag = nullptr;  // built-in code patch switch
  std::string reason;
  bool on = false;
  std::vector<std::vector<uint8_t>> saved;  // bytes under each write while on
};

struct BuiltIn {
  uint32_t title_id;
  uint64_t hash;
  std::string name;
  std::atomic<bool>* flag;
};

struct GuestVar {
  GuestVariableInfo info;
  std::unique_ptr<Setting<std::string>> setting;
  std::atomic<bool> changed{true};
  std::vector<uint8_t> want;      // bytes to hold; empty = leave the game's value
  GuestVariableBackup backup{};
  ScopeGuard change_guard;
};

class GuestVariableOwner final : public SettingOwner {
 public:
  GuestVariableOwner() : SettingOwner("guest") {}
};

struct State {
  std::mutex mutex;
  bool configured = false;
  bool apply = true;
  std::vector<std::filesystem::path> dirs;
  std::filesystem::path state_dir;
  kernel::GuestAddressSpace* memory = nullptr;
  std::vector<std::unique_ptr<File>> files;
  std::vector<Module> modules;
  std::vector<std::unique_ptr<Live>> live;
  std::unique_ptr<GuestVariableOwner> guest_var_owner;
  std::vector<std::unique_ptr<GuestVar>> guest_vars;
};

State& S() {
  static State* s = new State();
  return *s;
}
std::vector<BuiltIn>& BuiltIns() {
  static auto* v = new std::vector<BuiltIn>();
  return *v;
}
std::mutex& BuiltInMutex() {
  static auto* m = new std::mutex();
  return *m;
}

std::string FileName(const std::string& path) {
  return std::filesystem::path(path).filename().string();
}

std::filesystem::path StatePath(const Module& m) {
  return S().state_dir / std::format("{:08X}-{:016X}.txt", m.title_id, m.hash);
}

// Saved choices: "on|off<TAB>file<TAB>patch name".
std::map<std::string, bool> ReadChoices(const Module& m) {
  std::map<std::string, bool> out;
  std::ifstream in(StatePath(m));
  std::string line;
  while (std::getline(in, line)) {
    auto tab = line.find('\t');
    if (tab == std::string::npos) continue;
    out[line.substr(tab + 1)] = line.compare(0, tab, "on") == 0;
  }
  return out;
}

std::string ChoiceKey(const Live& l) {
  return FileName(l.file->path) + "\t" + l.patch->name;
}

void SaveChoices(size_t module) {
  auto& s = S();
  if (s.state_dir.empty()) return;
  std::error_code ec;
  std::filesystem::create_directories(s.state_dir, ec);
  const std::filesystem::path path = StatePath(s.modules[module]);
  std::filesystem::path tmp = path;
  tmp += std::format(".tmp-{}", getpid());
  std::ofstream out(tmp, std::ios::trunc);
  for (const auto& l : s.live) {
    if (!l->matched || l->module != module || l->reason.size()) continue;
    if (l->on != l->patch->default_on) out << (l->on ? "on\t" : "off\t") << ChoiceKey(*l) << "\n";
  }
  out.close();
  if (!out) {
    std::filesystem::remove(tmp, ec);
    return;
  }
  std::filesystem::rename(tmp, path, ec);
  if (ec) std::filesystem::remove(tmp, ec);
}

bool Committed(kernel::GuestAddressSpace* mem, uint32_t addr, size_t size) {
  for (uint32_t a : {addr, uint32_t(addr + (size ? size - 1 : 0))}) {
    auto* heap = mem->LookupHeap(a);
    kernel::HeapAllocation info{};
    if (!heap || !heap->QueryRegionInfo(a, &info) || !(info.state & kernel::kMemoryAllocationCommit)) return false;
  }
  return true;
}

// Copies bytes to guest memory. A built-in code patch's code bytes are compiled in (its flag switches them) and the
// guest code pages may be read-only, so only its data bytes are written.
void WriteBytes(const Live& l, uint32_t address, const uint8_t* bytes, size_t size) {
  auto& s = S();
  uint8_t* to = s.memory->TranslateVirtual(address);
  if (!l.flag) {
    // Data such as .rdata constants can sit on read-only pages: open them for the copy like canary does.
    // shortcut: the first page's protection is restored over the whole range, fine while writes stay in one section.
    auto* heap = s.memory->LookupHeap(address);
    uint32_t old = 0;
    const bool opened = heap && heap->Protect(address, uint32_t(size), kernel::kMemoryProtectRead | kernel::kMemoryProtectWrite, &old);
    std::memcpy(to, bytes, size);
    if (opened) heap->Protect(address, uint32_t(size), old);
    return;
  }
  const auto& code = s.modules[l.module].code;
  for (size_t i = 0; i < size; ++i) {
    const uint32_t a = address + uint32_t(i);
    bool in_code = false;
    for (const auto& r : code) in_code |= a >= r.begin && a < r.end;
    if (!in_code) to[i] = bytes[i];
  }
}

void WriteAll(const Live& l) {
  for (const auto& w : l.patch->writes) WriteBytes(l, w.address, w.bytes.data(), w.bytes.size());
}

bool Apply(Live& l, bool on, std::string* why) {
  auto& s = S();
  if (!l.reason.empty()) {
    if (why) *why = l.reason;
    return false;
  }
  if (on == l.on) return true;
  if (on) {
    for (const auto& w : l.patch->writes) {
      if (!Committed(s.memory, w.address, w.bytes.size())) {
        if (why) *why = std::format("address {:08X} is not mapped", w.address);
        return false;
      }
    }
    l.saved.clear();
    for (const auto& w : l.patch->writes) {
      const uint8_t* p = s.memory->TranslateVirtual(w.address);
      l.saved.emplace_back(p, p + w.bytes.size());
    }
    WriteAll(l);
  } else {
    for (size_t i = l.patch->writes.size(); i-- > 0;) {
      const auto& w = l.patch->writes[i];
      WriteBytes(l, w.address, l.saved[i].data(), l.saved[i].size());
    }
    // shortcut: overlapping patches are re-written over the restored bytes, their own saved bytes are kept.
    for (const auto& other : s.live) {
      if (other.get() != &l && other->on) WriteAll(*other);
    }
  }
  if (l.flag) l.flag->store(on, std::memory_order_release);
  l.on = on;
  for (const auto& w : l.patch->writes) {  // read back, so a log shows what the game now sees
    const uint8_t* p = s.memory->TranslateVirtual(w.address);
    std::string now;
    for (size_t i = 0; i < std::min<size_t>(w.bytes.size(), 8); ++i) now += std::format("{:02X}", p[i]);
    REXLOG_INFO("[patches]   {:08X} {} bytes, memory now {}", w.address, w.bytes.size(), now);
  }
  return true;
}

void LoadFiles() {
  auto& s = S();
  s.files.clear();
  for (const auto& dir : s.dirs) {
    std::error_code ec;
    std::vector<std::filesystem::path> paths;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) paths.push_back(e.path());
    std::ranges::sort(paths);
    for (const auto& path : paths) {
      if (!IsPatchFileName(path.filename().string())) continue;
      std::ifstream in(path, std::ios::binary);
      std::stringstream text;
      text << in.rdbuf();
      std::string error;
      auto file = ParseFile(text.str(), &error);
      if (!file) {
        REXLOG_WARN("[patches] skipped {}: {}", path.string(), error);
        continue;
      }
      file->path = path.string();
      s.files.push_back(std::make_unique<File>(std::move(*file)));
    }
  }
  std::string folders;
  for (const auto& dir : s.dirs) folders += (folders.empty() ? "" : ", ") + dir.string();
  REXLOG_INFO("[patches] {} patch files in {} folders ({})", s.files.size(), s.dirs.size(), folders);
}

}  // namespace

bool IsPatchFileName(std::string_view n) {
  if (n.size() < 8 + 11 || !n.ends_with(".patch.toml")) return false;
  return std::all_of(n.begin(), n.begin() + 8, IsHex);
}

std::optional<File> ParseFile(std::string_view text, std::string* error) {
  toml::table root;
  try {
    root = toml::parse(text);
  } catch (const toml::parse_error& e) {
    if (error) *error = std::string(e.description());
    return std::nullopt;
  }
  File f;
  auto name = root.get_as<std::string>("title_name");
  auto id = root.get_as<std::string>("title_id");
  const toml::node* hash = root.get("hash");
  if (!name || !id || !hash) {
    if (error) *error = "title_name, title_id and hash are required";
    return std::nullopt;
  }
  f.title_name = name->get();
  f.title_id = uint32_t(std::strtoul(id->get().c_str(), nullptr, 16));
  auto add_hash = [&](const toml::node& n) {
    if (auto v = n.value_exact<std::string>(); v && !v->empty()) {
      if (auto h = ParseHex64(*v)) f.hashes.push_back(*h);
    }
  };
  if (const auto* arr = hash->as_array()) {
    for (const auto& n : *arr) add_hash(n);
  } else {
    add_hash(*hash);
  }
  if (const auto* patches = root.get_as<toml::array>("patch")) {
    for (const auto& node : *patches) {
      const auto* t = node.as_table();
      if (!t) continue;
      Patch p;
      p.name = (*t)["name"].value_exact<std::string>().value_or("");
      p.desc = (*t)["desc"].value_exact<std::string>().value_or("");
      p.author = (*t)["author"].value_exact<std::string>().value_or("");
      p.default_on = (*t)["is_enabled"].value_exact<bool>().value_or(false);
      for (std::string_view type : {"array", "be16", "be32", "be64", "be8", "f32", "f64", "string", "u16string"}) {
        if (!ReadWrites(*t, type, p)) break;
      }
      f.patches.push_back(std::move(p));
    }
  }
  return f;
}

uint64_t HashCode(const uint8_t* bytes, size_t size) {
  return XXH3_64bits(bytes, size);
}

void Configure(std::vector<std::filesystem::path> dirs, std::filesystem::path state_dir, bool apply) {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  s.apply = apply;
  s.dirs = std::move(dirs);
  s.state_dir = std::move(state_dir);
  s.configured = true;
  LoadFiles();
}

bool Configured() {
  std::lock_guard lock(S().mutex);
  return S().configured;
}

void OnModuleLoaded(kernel::GuestAddressSpace* mem, const kernel::XEXModule& xex, uint32_t title_id) {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  if (!s.configured && s.guest_vars.empty()) return;
  s.memory = mem;

  const uint32_t base = xex.GetBaseAddress();
  const auto* heap = mem->LookupHeap(base);
  if (!heap) return;
  const auto& sec = xex.GetImage().GetSecurity();
  const uint32_t page = heap->GetPageSize();

  Module m;
  m.name = xex.GetName();
  m.title_id = title_id;
  int first = -1, last = -1;
  uint32_t at = base;
  for (uint32_t i = 0; i < uint32_t(sec.pages.size()); ++i) {
    const auto& d = sec.pages[i];
    const uint32_t size = d.page_count * page;
    if (d.type == kernel::kXEXSectionCode) {
      if (first < 0) first = int(i);
      last = int(i);
      m.code.push_back({at, at + size});
    }
    at += size;
  }
  if (first < 0) return;
  {
    // Canary's range (see file comment), on a copy with canary's import thunk stubs.
    const uint32_t begin = base + uint32_t(first) * page, end = base + uint32_t(last + 1) * page;
    const uint8_t* src = mem->TranslateVirtual(begin);
    std::vector<uint8_t> copy(src, src + (end - begin));
    static constexpr uint8_t kStub[16] = {0x44, 0, 0, 0x42, 0x4E, 0x80, 0, 0x20, 0x60, 0, 0, 0, 0x60, 0, 0, 0};
    for (const auto& lib : xex.GetImportLibraries()) {
      for (const auto& imp : lib.imports) {
        if (imp.thunk_address >= begin && imp.thunk_address + 16 <= end) {
          std::memcpy(copy.data() + (imp.thunk_address - begin), kStub, 16);
        }
        // Canary marks a function import's variable record 0xDEADC0DE.
        if (imp.thunk_address && imp.value_address >= begin && imp.value_address + 4 <= end) {
          static constexpr uint8_t kDead[4] = {0xDE, 0xAD, 0xC0, 0xDE};
          std::memcpy(copy.data() + (imp.value_address - begin), kDead, 4);
        }
      }
    }
    m.hash = HashCode(copy.data(), copy.size());
  }
  REXLOG_INFO("[patches] module {} title {:08X} hash {:016X}", m.name, m.title_id, m.hash);
  const size_t mi = s.modules.size();
  s.modules.push_back(m);
  const auto choices = ReadChoices(m);

  auto in_code = [&](const Write& w) {
    for (const auto& r : m.code) {
      if (w.address < r.end && w.address + w.bytes.size() > r.begin) return true;
    }
    return false;
  };

  std::vector<BuiltIn> built;
  {
    std::lock_guard bl(BuiltInMutex());
    built = BuiltIns();
  }
  size_t applied = 0, listed = 0;
  for (const auto& f : s.files) {
    if (f->title_id != title_id) continue;
    const bool matched = std::find(f->hashes.begin(), f->hashes.end(), m.hash) != f->hashes.end();
    for (const auto& p : f->patches) {
      auto l = std::make_unique<Live>();
      l->module = mi;
      l->file = f.get();
      l->patch = &p;
      l->matched = matched;
      l->kind = std::any_of(p.writes.begin(), p.writes.end(), in_code) ? Kind::kCode : Kind::kData;
      if (!matched) {
        l->reason = std::format("Made for another version of the game (this one is {:016X}).", m.hash);
      } else if (p.writes.empty()) {
        l->reason = p.parse_error.empty() ? "The patch has no writes." : "Malformed: " + p.parse_error + ".";
      } else if (l->kind == Kind::kCode) {
        for (const auto& b : built) {
          if (b.title_id == title_id && b.hash == m.hash && b.name == p.name) l->flag = b.flag;
        }
        if (!l->flag && s.apply) {
          l->reason = "Changes game code; this build does not include it (rebuild with the patch).";
        }
      }
      ++listed;
      Live& ref = *l;
      s.live.push_back(std::move(l));
      if (!ref.reason.empty() || !s.apply) continue;
      auto c = choices.find(ChoiceKey(ref));
      const bool want = c != choices.end() ? c->second : p.default_on;
      std::string why;
      if (want && Apply(ref, true, &why)) {
        ++applied;
        REXLOG_INFO("[patches] on at load: {}", p.name);
      } else if (want) {
        REXLOG_WARN("[patches] could not apply {}: {}", p.name, why);
      }
    }
  }
  if (listed) REXLOG_INFO("[patches] {} patches listed, {} on", listed, applied);
}

std::vector<Entry> List() {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  std::vector<Entry> out;
  for (size_t i = 0; i < s.live.size(); ++i) {
    const Live& l = *s.live[i];
    Entry e;
    e.id = i;
    e.title = l.patch->name.empty() ? "(unnamed patch)" : l.patch->name;
    e.desc = l.patch->desc;
    e.author = l.patch->author;
    e.file = FileName(l.file->path);
    e.kind = l.kind;
    e.available = l.reason.empty();
    e.built_in = l.flag != nullptr;
    e.on = l.on;
    e.reason = l.reason;
    out.push_back(std::move(e));
  }
  // Usable first, then the file order.
  std::stable_sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.available > b.available; });
  return out;
}

bool SetEnabled(size_t id, bool on, std::string* why) {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  if (id >= s.live.size()) return false;
  Live& l = *s.live[id];
  if (!Apply(l, on, why)) return false;
  REXLOG_INFO("[patches] {} {}", l.patch->name, on ? "on" : "off");
  SaveChoices(l.module);
  return true;
}

namespace {
void HoldGuestVariables(State& s);
}  // namespace

void HoldEnabled() {
  auto& s = S();
  std::unique_lock lock(s.mutex, std::try_to_lock);
  if (!lock || !s.memory) return;
  HoldGuestVariables(s);
  for (const auto& l : s.live) {
    if (!l->on || l->flag) continue;
    for (size_t i = 0; i < l->patch->writes.size(); ++i) {
      const auto& w = l->patch->writes[i];
      const uint8_t* p = s.memory->TranslateVirtual(w.address);
      if (!std::memcmp(p, w.bytes.data(), w.bytes.size())) continue;
      l->saved[i].assign(p, p + w.bytes.size());
      WriteBytes(*l, w.address, w.bytes.data(), w.bytes.size());
    }
  }
}

// ---- Guest variables ---------------------------------------------------------------------------------------

namespace {

// Guest (big-endian) bytes for a setting text; empty when the text means "the game's own value".
std::vector<uint8_t> GuestBytes(const std::string& type, const std::string& text, bool* bad) {
  std::vector<uint8_t> out;
  *bad = false;
  if (text.empty() || text == "default") return out;
  char* end = nullptr;
  if (type == "f32") {
    const float f = std::strtof(text.c_str(), &end);
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    PushBE(out, bits);
  } else if (type == "u8") {
    if (text == "on" || text == "true") return {1};
    if (text == "off" || text == "false") return {0};
    out.push_back(uint8_t(std::strtoul(text.c_str(), &end, 0)));
  } else if (type == "i32") {
    PushBE(out, uint32_t(int32_t(std::strtol(text.c_str(), &end, 0))));
  } else {
    PushBE(out, uint32_t(std::strtoul(text.c_str(), &end, 0)));
  }
  if (!end || end == text.c_str() || *end) {
    *bad = true;
    out.clear();
  }
  return out;
}

// Where the value sits now (0 = not reachable yet: module not loaded, pointer null or memory not committed).
uint32_t GuestAddress(State& s, const GuestVariableInfo& v, size_t size) {
  if (v.module_hash && std::none_of(s.modules.begin(), s.modules.end(),
                                    [&](const Module& m) { return m.hash == v.module_hash; }))
    return 0;
  uint32_t at = v.address;
  if (v.pointer) {
    if (v.pointer > std::numeric_limits<uint32_t>::max() - 3) return 0;
    const uint8_t* p = s.memory->TryTranslateVirtual<const uint8_t*>(v.pointer);
    if (!p || !s.memory->TryTranslateVirtual<const uint8_t*>(v.pointer + 3)) return 0;
    const uint32_t base = uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3];
    if (!base || at > std::numeric_limits<uint32_t>::max() - base) return 0;
    at += base;
  }
  if (!at || at > std::numeric_limits<uint32_t>::max() - (size - 1)) return 0;
  return s.memory->TryTranslateVirtual<const uint8_t*>(at) &&
                 s.memory->TryTranslateVirtual<const uint8_t*>(at + uint32_t(size - 1))
             ? at
             : 0;
}

// Protect each page independently, since a value can straddle pages with different permissions.
bool WriteGuestValue(State& s, uint32_t address, const std::vector<uint8_t>& value) {
  std::array<std::pair<uint32_t, uint32_t>, 4> opened{};
  size_t count = 0;
  auto restore = ScopeGuard([&] {
    while (count) {
      const auto [at, protection] = opened[--count];
      s.memory->LookupHeap(at)->Protect(at, 1, protection);
    }
  });
  for (size_t i = 0; i < value.size();) {
    const uint32_t at = address + uint32_t(i);
    auto* heap = s.memory->LookupHeap(at);
    if (!heap) return false;
    uint32_t previous = 0;
    if (!heap->Protect(at, 1, kernel::kMemoryProtectRead | kernel::kMemoryProtectWrite,
                       &previous))
      return false;
    opened[count++] = {at, previous};
    const uint32_t page_size = heap->GetPageSize();
    i += page_size - (at % page_size);
  }
  std::memcpy(s.memory->TranslateVirtual(address), value.data(), value.size());
  return true;
}

bool BackupMatches(State& s, const GuestVariableInfo& info, const GuestVariableBackup& backup) {
  return backup.address && GuestAddress(s, info, backup.applied.size()) == backup.address &&
         std::memcmp(s.memory->TranslateVirtual(backup.address), backup.applied.data(),
                     backup.applied.size()) == 0;
}

void HoldGuestVariables(State& s) {
  for (auto& g : s.guest_vars) {
    if (g->changed.exchange(false)) {
      bool bad = false;
      g->want = GuestBytes(g->info.type, g->setting->Get(), &bad);
      if (bad) {
        REXLOG_WARN("[guest] {} = {} is not a {} value; left to the game", g->info.name,
                    g->setting->Get(), g->info.type);
      }
    }
    if (!BackupMatches(s, g->info, g->backup)) g->backup = {};
    if (g->want.empty()) {
      if (g->backup.address && WriteGuestValue(s, g->backup.address, g->backup.game_value)) {
        REXLOG_INFO("[guest] {} back to the game's value at {:08X}", g->info.name, g->backup.address);
        g->backup = {};
      }
      continue;
    }
    const uint32_t at = GuestAddress(s, g->info, g->want.size());
    if (!at) continue;
    const uint8_t* current = s.memory->TranslateVirtual(at);
    if (std::memcmp(current, g->want.data(), g->want.size()) == 0) continue;

    const bool first = !g->backup.address;
    auto original = first ? std::vector<uint8_t>(current, current + g->want.size())
                          : g->backup.game_value;
    if (WriteGuestValue(s, at, g->want)) {
      g->backup = {g->info.name, at, std::move(original), g->want};
      if (first) {
        REXLOG_INFO("[guest] {} = {} written at {:08X}", g->info.name, g->setting->Get(), at);
      }
    }
  }
}

}  // namespace

void ClearGuestVariablesLocked(State& s) {
  if (s.guest_var_owner) {
    REX_SETTINGS().Unregister(*s.guest_var_owner);
  }
  s.guest_vars.clear();
  s.guest_var_owner.reset();
}

void ClearGuestVariables() {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  ClearGuestVariablesLocked(s);
}

Result<void> ConfigureGuestVariables(const std::vector<GuestVariableInfo>& vars) {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  ClearGuestVariablesLocked(s);
  if (vars.empty()) return Ok();
  s.guest_var_owner = std::make_unique<GuestVariableOwner>();
  for (const auto& v : vars) {
    auto g = std::make_unique<GuestVar>();
    g->info = v;
    const std::string help = v.description.empty() ? "Guest value " + v.name : v.description;
    g->setting = std::make_unique<Setting<std::string>>(s.guest_var_owner.get(), v.name,
                                                        std::string("default"), help);
    auto* raw = g.get();
    g->change_guard = g->setting->OnChange([raw](const std::string&) { raw->changed = true; });
    s.guest_vars.push_back(std::move(g));
  }
  if (auto added = REX_SETTINGS().Register(*s.guest_var_owner); !added) {
    s.guest_vars.clear();
    s.guest_var_owner.reset();
    return added;
  }
  REXLOG_INFO("[guest] {} variable(s) from the game manifest", s.guest_vars.size());
  return Ok();
}

bool GuestStateIdle() {
  return std::unique_lock(S().mutex, std::try_to_lock).owns_lock();
}

std::vector<GuestVariableBackup> CaptureGuestVariableBackups() {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  std::vector<GuestVariableBackup> backups;
  for (const auto& g : s.guest_vars) {
    if (s.memory && BackupMatches(s, g->info, g->backup)) backups.push_back(g->backup);
  }
  return backups;
}

void RestoreGuestVariableBackups(const std::vector<GuestVariableBackup>& backups) {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  for (auto& g : s.guest_vars) {
    g->backup = {};
    if (!s.memory) continue;
    const size_t size = g->info.type == "u8" ? 1 : 4;
    for (const auto& backup : backups) {
      if (backup.name == g->info.name && backup.game_value.size() == size &&
          backup.applied.size() == size && BackupMatches(s, g->info, backup)) {
        g->backup = backup;
        break;
      }
    }
  }
  if (s.memory) HoldGuestVariables(s);
}

void OnTitleUnloaded() {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  for (const auto& l : s.live) {
    if (l->flag) l->flag->store(false);
  }
  s.live.clear();
  s.modules.clear();
  s.files.clear();
  s.configured = false;
  s.memory = nullptr;
  for (auto& g : s.guest_vars) g->backup = {};
}

std::vector<uint8_t> Peek(uint32_t address, size_t size) {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  if (!s.memory || !size || !Committed(s.memory, address, size)) return {};
  const uint8_t* p = s.memory->TranslateVirtual(address);
  return {p, p + size};
}

std::vector<std::string> ModuleSummary() {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  std::vector<std::string> out;
  for (const auto& m : s.modules) out.push_back(std::format("{} {:08X} {:016X}", m.name, m.title_id, m.hash));
  return out;
}

std::vector<BuildPatch> CodePatchesForBuild() {
  auto& s = S();
  std::lock_guard lock(s.mutex);
  std::vector<BuildPatch> out;
  for (const auto& l : s.live) {
    if (!l->matched || l->kind != Kind::kCode || l->patch->writes.empty()) continue;
    const Module& m = s.modules[l->module];
    BuildPatch b{l->patch->name, m.title_id, m.hash, {}};
    for (const auto& w : l->patch->writes) {
      for (size_t i = 0; i < w.bytes.size(); ++i) {
        const uint32_t a = w.address + uint32_t(i), word = a & ~3u;
        bool code = false;
        for (const auto& r : m.code) code |= word >= r.begin && word < r.end;
        if (!code) continue;  // the data part is written by Apply at run time
        auto it = b.words.find(word);
        if (it == b.words.end()) {
          const uint8_t* p = s.memory->TranslateVirtual(word);
          it = b.words.emplace(word, uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]).first;
        }
        const int shift = 8 * (3 - int(a & 3));
        it->second = (it->second & ~(0xFFu << shift)) | uint32_t(w.bytes[i]) << shift;
      }
    }
    out.push_back(std::move(b));
  }
  return out;
}

void RegisterBuiltIn(uint32_t title_id, uint64_t module_hash, std::string_view patch_name, std::atomic<bool>* flag) {
  std::lock_guard lock(BuiltInMutex());
  BuiltIns().push_back({title_id, module_hash, std::string(patch_name), flag});
}

IGamePatches& GamePatchesInterface() {
  struct Served final : IGamePatches {
    std::vector<Entry> ListPatches() override { return List(); }
    bool SetPatchEnabled(size_t id, bool on, std::string* why) override { return SetEnabled(id, on, why); }
    std::vector<std::string> LoadedModules() override { return ModuleSummary(); }
    std::filesystem::path UserFolder() override {
      std::lock_guard lock(S().mutex);
      return S().state_dir.parent_path();
    }
  };
  static Served served;
  return served;
}

}  // namespace rex::patches
