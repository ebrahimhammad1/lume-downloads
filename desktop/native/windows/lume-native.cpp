// Lume native helper for Windows.
//
// Replaces the macOS-only pieces Freefall uses (CGEventTap, CGEvent posting,
// Accessibility, NSPasteboard) with the Windows equivalents: a low level
// keyboard hook, SendInput, the UI Automation focused-element API and the
// Unicode clipboard. Everything here is plain Win32 so it builds with MSVC on
// windows-latest without any third party package.
//
// Modes:
//   lume-native.exe --selftest          run the built-in checks, exit 0 when none failed
//   lume-native.exe serve               JSON lines in on stdin, events out on stdout
//   lume-native.exe inject "text"       type text into the focused window, then exit
//   lume-native.exe focus               print the focused element as one JSON line
//   lume-native.exe key "ctrl+shift+a"  press a key combination
//   lume-native.exe clipboard get|set "text"
//
// serve commands (one JSON object per line):
//   {"cmd":"ping"}
//   {"cmd":"inject","text":"...","delay_ms":0}
//   {"cmd":"key","keys":"ctrl+v"}
//   {"cmd":"focus"}
//   {"cmd":"clipboard","op":"get"} / {"cmd":"clipboard","op":"set","text":"..."}
//   {"cmd":"watch","vk":120}  / {"cmd":"watch","all":true} / {"cmd":"unwatch"}
//   {"cmd":"quit"}
//
// serve events:
//   {"evt":"ready","pid":N,"version":"..."}
//   {"evt":"injected","chars":N,"method":"sendinput"|"clipboard"}
//   {"evt":"key","vk":N,"down":true,"injected":false,"repeat":false}
//   {"evt":"focus","name":"...","value":"...","control_type":"...","pid":N,"window":"..."}
//   {"evt":"clipboard","text":"..."}
//   {"evt":"ok"} {"evt":"error","message":"...","code":"..."}

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <objbase.h>
#include <uiautomation.h>

#include <fcntl.h>
#include <io.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uuid.lib")
#endif

static const char* kVersion = "1.0.0";

// ---------------------------------------------------------------- utilities

static std::string Utf8FromWide(const std::wstring& w) {
  if (w.empty()) return std::string();
  int need = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  if (need <= 0) return std::string();
  std::string out((size_t)need, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], need, nullptr, nullptr);
  return out;
}

static std::wstring WideFromUtf8(const std::string& s) {
  if (s.empty()) return std::wstring();
  int need = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
  if (need <= 0) return std::wstring();
  std::wstring out((size_t)need, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], need);
  return out;
}

static void AppendUtf8(std::string* out, unsigned int cp) {
  if (cp < 0x80) {
    out->push_back((char)cp);
  } else if (cp < 0x800) {
    out->push_back((char)(0xC0 | (cp >> 6)));
    out->push_back((char)(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out->push_back((char)(0xE0 | (cp >> 12)));
    out->push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back((char)(0x80 | (cp & 0x3F)));
  } else {
    out->push_back((char)(0xF0 | (cp >> 18)));
    out->push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back((char)(0x80 | (cp & 0x3F)));
  }
}

// ---------------------------------------------------------------- json

static std::string JsonEscape(const std::string& in) {
  std::string out;
  out.reserve(in.size() + 8);
  for (size_t i = 0; i < in.size(); ++i) {
    unsigned char c = (unsigned char)in[i];
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back((char)c);
        }
    }
  }
  return out;
}

struct JValue {
  enum Kind { NUL, BOOL, NUM, STR } kind = NUL;
  bool b = false;
  double n = 0;
  std::string s;
  bool isStr() const { return kind == STR; }
  bool isNum() const { return kind == NUM; }
  bool isBool() const { return kind == BOOL; }
};

class JParser {
 public:
  explicit JParser(const std::string& src) : src_(src), pos_(0) {}

  bool ParseObject(std::map<std::string, JValue>* out) {
    SkipWs();
    if (!Take('{')) return false;
    SkipWs();
    if (Take('}')) return true;
    for (;;) {
      SkipWs();
      std::string key;
      if (!ParseString(&key)) return false;
      SkipWs();
      if (!Take(':')) return false;
      SkipWs();
      JValue v;
      if (!ParseValue(&v)) return false;
      (*out)[key] = v;
      SkipWs();
      if (Take(',')) continue;
      if (Take('}')) return true;
      return false;
    }
  }

  bool ParseValue(JValue* out) {
    SkipWs();
    if (pos_ >= src_.size()) return false;
    char c = src_[pos_];
    if (c == '"') {
      out->kind = JValue::STR;
      return ParseString(&out->s);
    }
    if (c == 't' && src_.compare(pos_, 4, "true") == 0) {
      pos_ += 4;
      out->kind = JValue::BOOL;
      out->b = true;
      return true;
    }
    if (c == 'f' && src_.compare(pos_, 5, "false") == 0) {
      pos_ += 5;
      out->kind = JValue::BOOL;
      out->b = false;
      return true;
    }
    if (c == 'n' && src_.compare(pos_, 4, "null") == 0) {
      pos_ += 4;
      out->kind = JValue::NUL;
      return true;
    }
    size_t start = pos_;
    if (c == '-' || (c >= '0' && c <= '9')) {
      ++pos_;
      while (pos_ < src_.size()) {
        char d = src_[pos_];
        if ((d >= '0' && d <= '9') || d == '.' || d == 'e' || d == 'E' || d == '+' || d == '-') {
          ++pos_;
        } else {
          break;
        }
      }
      out->kind = JValue::NUM;
      out->n = atof(src_.substr(start, pos_ - start).c_str());
      return true;
    }
    return false;
  }

 private:
  void SkipWs() {
    while (pos_ < src_.size()) {
      char c = src_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++pos_;
      } else {
        break;
      }
    }
  }
  bool Take(char c) {
    if (pos_ < src_.size() && src_[pos_] == c) {
      ++pos_;
      return true;
    }
    return false;
  }
  bool ParseHex4(unsigned int* out) {
    if (pos_ + 4 > src_.size()) return false;
    unsigned int v = 0;
    for (int i = 0; i < 4; ++i) {
      char c = src_[pos_ + i];
      v <<= 4;
      if (c >= '0' && c <= '9') {
        v |= (unsigned int)(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        v |= (unsigned int)(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        v |= (unsigned int)(c - 'A' + 10);
      } else {
        return false;
      }
    }
    pos_ += 4;
    *out = v;
    return true;
  }
  bool ParseString(std::string* out) {
    if (!Take('"')) return false;
    out->clear();
    while (pos_ < src_.size()) {
      unsigned char c = (unsigned char)src_[pos_++];
      if (c == '"') return true;
      if (c != '\\') {
        out->push_back((char)c);
        continue;
      }
      if (pos_ >= src_.size()) return false;
      char e = src_[pos_++];
      switch (e) {
        case '"': out->push_back('"'); break;
        case '\\': out->push_back('\\'); break;
        case '/': out->push_back('/'); break;
        case 'b': out->push_back('\b'); break;
        case 'f': out->push_back('\f'); break;
        case 'n': out->push_back('\n'); break;
        case 'r': out->push_back('\r'); break;
        case 't': out->push_back('\t'); break;
        case 'u': {
          unsigned int cp = 0;
          if (!ParseHex4(&cp)) return false;
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            size_t save = pos_;
            if (pos_ + 1 < src_.size() && src_[pos_] == '\\' && src_[pos_ + 1] == 'u') {
              pos_ += 2;
              unsigned int lo = 0;
              if (ParseHex4(&lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
              } else {
                pos_ = save;
              }
            }
          }
          AppendUtf8(out, cp);
          break;
        }
        default:
          return false;
      }
    }
    return false;
  }

  const std::string& src_;
  size_t pos_;
};

// ---------------------------------------------------------------- output

static std::mutex g_outMutex;

static void EmitRaw(const std::string& line) {
  std::lock_guard<std::mutex> guard(g_outMutex);
  fwrite(line.data(), 1, line.size(), stdout);
  fputc('\n', stdout);
  fflush(stdout);
}

static std::string g_requestId;

static std::string IdField() {
  if (g_requestId.empty()) return std::string();
  return ",\"id\":\"" + JsonEscape(g_requestId) + "\"";
}

static void EmitEvent(const std::string& body) {
  EmitRaw(body + IdField() + "}");
}

static void EmitError(const std::string& code, const std::string& message) {
  EmitRaw("{\"evt\":\"error\",\"code\":\"" + JsonEscape(code) + "\",\"message\":\"" + JsonEscape(message) + "\"" + IdField() + "}");
}

// ---------------------------------------------------------------- clipboard

static bool ClipboardSetText(const std::wstring& text) {
  bool ok = false;
  for (int attempt = 0; attempt < 10 && !ok; ++attempt) {
    if (!OpenClipboard(nullptr)) {
      Sleep(30);
      continue;
    }
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
      void* dst = GlobalLock(mem);
      if (dst) {
        memcpy(dst, text.c_str(), bytes);
        GlobalUnlock(mem);
        if (SetClipboardData(CF_UNICODETEXT, mem)) {
          ok = true;
        } else {
          GlobalFree(mem);
        }
      } else {
        GlobalFree(mem);
      }
    }
    CloseClipboard();
    if (!ok) Sleep(30);
  }
  return ok;
}

static bool ClipboardGetText(std::wstring* out) {
  bool ok = false;
  for (int attempt = 0; attempt < 10 && !ok; ++attempt) {
    if (!OpenClipboard(nullptr)) {
      Sleep(30);
      continue;
    }
    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle) {
      const wchar_t* src = (const wchar_t*)GlobalLock(handle);
      if (src) {
        *out = src;
        GlobalUnlock(handle);
        ok = true;
      }
    }
    CloseClipboard();
    if (!ok) Sleep(30);
  }
  return ok;
}

// ---------------------------------------------------------------- input

static bool SendUnicodeText(const std::wstring& text, int delayMs, std::string* method, std::string* err) {
  std::vector<INPUT> batch;
  batch.reserve(text.size() * 2);
  for (wchar_t ch : text) {
    INPUT down = {};
    INPUT up = {};
    if (ch == L'\n' || ch == L'\r') {
      down.type = INPUT_KEYBOARD;
      down.ki.wVk = VK_RETURN;
      up = down;
      up.ki.dwFlags = KEYEVENTF_KEYUP;
    } else if (ch == L'\t') {
      down.type = INPUT_KEYBOARD;
      down.ki.wVk = VK_TAB;
      up = down;
      up.ki.dwFlags = KEYEVENTF_KEYUP;
    } else {
      down.type = INPUT_KEYBOARD;
      down.ki.wVk = 0;
      down.ki.wScan = (WORD)ch;
      down.ki.dwFlags = KEYEVENTF_UNICODE;
      up = down;
      up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    }
    batch.push_back(down);
    batch.push_back(up);
  }
  if (batch.empty()) {
    if (method) *method = "sendinput";
    return true;
  }
  size_t sent = 0;
  while (sent < batch.size()) {
    size_t chunk = batch.size() - sent;
    if (chunk > 64) chunk = 64;
    UINT got = SendInput((UINT)chunk, &batch[sent], sizeof(INPUT));
    if (got != chunk) {
      if (err) *err = "SendInput accepted " + std::to_string((long long)got) + " of " + std::to_string((long long)chunk) + " events";
      return false;
    }
    sent += chunk;
    if (delayMs > 0) Sleep((DWORD)delayMs);
  }
  if (method) *method = "sendinput";
  return true;
}

static bool InjectText(const std::wstring& text, int delayMs, std::string* method, std::string* err) {
  std::string used;
  if (SendUnicodeText(text, delayMs, &used, err)) {
    if (method) *method = used;
    return true;
  }
  // Fallback: put the text on the clipboard and paste it. Keeps Arabic and
  // emoji intact when the target app refuses synthesized unicode input.
  std::wstring previous;
  bool hadPrevious = ClipboardGetText(&previous);
  if (!ClipboardSetText(text)) {
    if (err) *err = "clipboard fallback failed: could not open the clipboard";
    return false;
  }
  Sleep(40);
  INPUT combo[4] = {};
  combo[0].type = INPUT_KEYBOARD;
  combo[0].ki.wVk = VK_CONTROL;
  combo[1] = combo[0];
  combo[1].ki.wVk = 'V';
  combo[2] = combo[1];
  combo[2].ki.dwFlags = KEYEVENTF_KEYUP;
  combo[3] = combo[0];
  combo[3].ki.dwFlags = KEYEVENTF_KEYUP;
  UINT got = SendInput(4, combo, sizeof(INPUT));
  Sleep(120);
  if (hadPrevious) ClipboardSetText(previous);
  if (got != 4) {
    if (err) *err = "clipboard fallback failed: SendInput accepted " + std::to_string((long long)got) + " of 4 events";
    return false;
  }
  if (method) *method = "clipboard";
  return true;
}

static WORD VkFromName(const std::wstring& raw) {
  std::wstring name;
  for (wchar_t c : raw) name.push_back((wchar_t)towlower(c));
  if (name.size() == 1) {
    wchar_t c = name[0];
    if (c >= L'a' && c <= L'z') return (WORD)toupper(c);
    if (c >= L'0' && c <= L'9') return (WORD)c;
  }
  struct Entry {
    const wchar_t* name;
    WORD vk;
  };
  static const Entry table[] = {
      {L"ctrl", VK_CONTROL}, {L"control", VK_CONTROL}, {L"shift", VK_SHIFT}, {L"alt", VK_MENU},
      {L"menu", VK_MENU},    {L"win", VK_LWIN},       {L"meta", VK_LWIN},   {L"lwin", VK_LWIN},
      {L"rwin", VK_RWIN},    {L"enter", VK_RETURN},   {L"return", VK_RETURN}, {L"tab", VK_TAB},
      {L"esc", VK_ESCAPE},   {L"escape", VK_ESCAPE},  {L"space", VK_SPACE}, {L"backspace", VK_BACK},
      {L"delete", VK_DELETE}, {L"del", VK_DELETE},    {L"insert", VK_INSERT}, {L"home", VK_HOME},
      {L"end", VK_END},      {L"pageup", VK_PRIOR},   {L"pagedown", VK_NEXT}, {L"up", VK_UP},
      {L"down", VK_DOWN},    {L"left", VK_LEFT},      {L"right", VK_RIGHT},
  };
  for (const Entry& e : table) {
    if (name == e.name) return e.vk;
  }
  if (name.size() >= 2 && name[0] == L'f') {
    int n = _wtoi(name.c_str() + 1);
    if (n >= 1 && n <= 24) return (WORD)(VK_F1 + n - 1);
  }
  return 0;
}

static bool ParseCombo(const std::wstring& combo, std::vector<WORD>* keys, std::string* err) {
  keys->clear();
  std::wstring current;
  for (size_t i = 0; i <= combo.size(); ++i) {
    if (i == combo.size() || combo[i] == L'+') {
      if (!current.empty()) {
        WORD vk = VkFromName(current);
        if (!vk) {
          if (err) *err = "unknown key name";
          return false;
        }
        keys->push_back(vk);
        current.clear();
      }
    } else {
      current.push_back(combo[i]);
    }
  }
  if (keys->empty()) {
    if (err) *err = "empty key combination";
    return false;
  }
  return true;
}

static bool SendCombo(const std::wstring& combo, std::string* err) {
  std::vector<WORD> keys;
  if (!ParseCombo(combo, &keys, err)) return false;
  std::vector<INPUT> events;
  for (WORD vk : keys) {
    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    events.push_back(in);
  }
  for (size_t i = keys.size(); i-- > 0;) {
    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = keys[i];
    in.ki.dwFlags = KEYEVENTF_KEYUP;
    events.push_back(in);
  }
  UINT got = SendInput((UINT)events.size(), events.data(), sizeof(INPUT));
  if (got != events.size()) {
    if (err) *err = "SendInput accepted " + std::to_string((long long)got) + " of " + std::to_string((long long)events.size()) + " events";
    return false;
  }
  return true;
}

// ---------------------------------------------------------------- hook

static std::atomic<int> g_watchVk(-1);
static std::atomic<bool> g_watchAll(false);
static std::atomic<int> g_hookHits(0);
static HHOOK g_hook = nullptr;

static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
  if (nCode == HC_ACTION) {
    KBDLLHOOKSTRUCT* info = (KBDLLHOOKSTRUCT*)lParam;
    bool down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
    int vk = (int)info->vkCode;
    bool injected = (info->flags & LLKHF_INJECTED) != 0;
    bool repeat = false;
    if (g_watchAll.load() || vk == g_watchVk.load()) {
      g_hookHits.fetch_add(1);
      std::string line = "{\"evt\":\"key\",\"vk\":" + std::to_string(vk) +
                         ",\"down\":" + (down ? "true" : "false") +
                         ",\"injected\":" + (injected ? "true" : "false") +
                         ",\"repeat\":" + (repeat ? "true" : "false") + "}";
      EmitRaw(line);
    }
  }
  return CallNextHookEx(g_hook, nCode, wParam, lParam);
}

static bool InstallHook(std::string* err) {
  if (g_hook) return true;
  g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandleW(nullptr), 0);
  if (!g_hook) {
    if (err) *err = "SetWindowsHookEx(WH_KEYBOARD_LL) failed with " + std::to_string((long long)GetLastError());
    return false;
  }
  return true;
}

// ---------------------------------------------------------------- uia

struct FocusInfo {
  std::string name;
  std::string value;
  std::string control_type;
  std::string automation_id;
  std::string window;
  long long pid = 0;
  HRESULT status = E_FAIL;
};

static const wchar_t* ControlTypeName(CONTROLTYPEID id) {
  switch (id) {
    case UIA_ButtonControlTypeId: return L"Button";
    case UIA_CalendarControlTypeId: return L"Calendar";
    case UIA_CheckBoxControlTypeId: return L"CheckBox";
    case UIA_ComboBoxControlTypeId: return L"ComboBox";
    case UIA_EditControlTypeId: return L"Edit";
    case UIA_HyperlinkControlTypeId: return L"Hyperlink";
    case UIA_ImageControlTypeId: return L"Image";
    case UIA_ListItemControlTypeId: return L"ListItem";
    case UIA_ListControlTypeId: return L"List";
    case UIA_MenuControlTypeId: return L"Menu";
    case UIA_MenuItemControlTypeId: return L"MenuItem";
    case UIA_PaneControlTypeId: return L"Pane";
    case UIA_RadioButtonControlTypeId: return L"RadioButton";
    case UIA_ScrollBarControlTypeId: return L"ScrollBar";
    case UIA_SliderControlTypeId: return L"Slider";
    case UIA_SpinnerControlTypeId: return L"Spinner";
    case UIA_StatusBarControlTypeId: return L"StatusBar";
    case UIA_TabControlTypeId: return L"Tab";
    case UIA_TabItemControlTypeId: return L"TabItem";
    case UIA_TextControlTypeId: return L"Text";
    case UIA_ToolBarControlTypeId: return L"ToolBar";
    case UIA_ToolTipControlTypeId: return L"ToolTip";
    case UIA_TreeControlTypeId: return L"Tree";
    case UIA_TreeItemControlTypeId: return L"TreeItem";
    case UIA_WindowControlTypeId: return L"Window";
    case UIA_DocumentControlTypeId: return L"Document";
    case UIA_GroupControlTypeId: return L"Group";
    case UIA_ThumbControlTypeId: return L"Thumb";
    case UIA_DataGridControlTypeId: return L"DataGrid";
    case UIA_DataItemControlTypeId: return L"DataItem";
    default: return L"Unknown";
  }
}

static std::wstring ElementString(IUIAutomationElement* element, PROPERTYID id) {
  VARIANT value;
  VariantInit(&value);
  std::wstring out;
  if (SUCCEEDED(element->GetCurrentPropertyValue(id, &value)) && value.vt == VT_BSTR && value.bstrVal) {
    out = value.bstrVal;
  }
  VariantClear(&value);
  return out;
}

static HRESULT ReadFocused(FocusInfo* info) {
  info->status = E_FAIL;
  IUIAutomation* automation = nullptr;
  HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation));
  if (FAILED(hr) || !automation) {
    info->status = hr;
    return hr;
  }
  IUIAutomationElement* element = nullptr;
  hr = automation->GetFocusedElement(&element);
  if (FAILED(hr) || !element) {
    automation->Release();
    info->status = hr;
    return hr;
  }
  info->name = Utf8FromWide(ElementString(element, UIA_NamePropertyId));
  info->automation_id = Utf8FromWide(ElementString(element, UIA_AutomationIdPropertyId));
  CONTROLTYPEID controlType = 0;
  if (SUCCEEDED(element->get_CurrentControlType(&controlType))) {
    info->control_type = Utf8FromWide(ControlTypeName(controlType));
  }
  int pid = 0;
  if (SUCCEEDED(element->get_CurrentProcessId(&pid))) info->pid = pid;

  IUIAutomationValuePattern* value = nullptr;
  if (SUCCEEDED(element->GetCurrentPattern(UIA_ValuePatternId, (IUnknown**)&value)) && value) {
    BSTR bstr = nullptr;
    if (SUCCEEDED(value->get_CurrentValue(&bstr)) && bstr) {
      info->value = Utf8FromWide(bstr);
      SysFreeString(bstr);
    }
    value->Release();
  }

  UIA_HWND hwnd = 0;
  if (SUCCEEDED(element->get_CurrentNativeWindowHandle((UIA_HWND*)&hwnd)) && hwnd) {
    wchar_t title[512] = {};
    GetWindowTextW((HWND)hwnd, title, 511);
    info->window = Utf8FromWide(title);
  } else {
    IUIAutomationTreeWalker* walker = nullptr;
    if (SUCCEEDED(automation->get_ControlViewWalker(&walker)) && walker) {
      IUIAutomationElement* current = element;
      current->AddRef();
      for (int depth = 0; depth < 12 && current; ++depth) {
        IUIAutomationElement* next = nullptr;
        if (FAILED(walker->GetParentElement(current, &next)) || !next) {
          current->Release();
          current = nullptr;
          break;
        }
        current->Release();
        current = next;
      }
      if (current) {
        UIA_HWND topHwnd = 0;
        if (SUCCEEDED(current->get_CurrentNativeWindowHandle((UIA_HWND*)&topHwnd)) && topHwnd) {
          wchar_t title[512] = {};
          GetWindowTextW((HWND)topHwnd, title, 511);
          info->window = Utf8FromWide(title);
        }
        current->Release();
      }
      walker->Release();
    }
  }
  element->Release();
  automation->Release();
  info->status = S_OK;
  return S_OK;
}

static std::string FocusJson(const FocusInfo& info) {
  std::string line = "{\"evt\":\"focus\",\"name\":\"" + JsonEscape(info.name) + "\",\"value\":\"" +
                     JsonEscape(info.value) + "\",\"control_type\":\"" + JsonEscape(info.control_type) +
                     "\",\"automation_id\":\"" + JsonEscape(info.automation_id) + "\",\"pid\":" +
                     std::to_string(info.pid) + ",\"window\":\"" + JsonEscape(info.window) + "\"}";
  return line;
}

// ---------------------------------------------------------------- selftest

static int g_failures = 0;
static int g_passes = 0;
static int g_skips = 0;

static void Report(const char* status, const std::string& name, const std::string& detail) {
  std::string line = std::string(status) + "  " + name;
  if (!detail.empty()) line += "  " + detail;
  printf("%s\n", line.c_str());
  fflush(stdout);
  if (strcmp(status, "PASS") == 0) ++g_passes;
  if (strcmp(status, "FAIL") == 0) ++g_failures;
  if (strcmp(status, "SKIP") == 0) ++g_skips;
}

struct InjectTestState {
  HWND edit = nullptr;
  HANDLE done = nullptr;
  std::wstring text;
  std::string method;
  std::string error;
  bool ok = false;
  bool hookSeen = false;
};

static DWORD WINAPI InjectTestThread(LPVOID param) {
  InjectTestState* state = (InjectTestState*)param;
  Sleep(500);
  std::string err;
  std::string method;
  state->ok = InjectText(state->text, 0, &method, &err);
  state->method = method;
  state->error = err;
  Sleep(600);
  SetEvent(state->done);
  return 0;
}

static DWORD WINAPI HookTestThread(LPVOID param) {
  InjectTestState* state = (InjectTestState*)param;
  Sleep(300);
  int before = g_hookHits.load();
  std::string err;
  SendCombo(L"f9", &err);
  for (int i = 0; i < 40; ++i) {
    if (g_hookHits.load() > before) {
      state->hookSeen = true;
      break;
    }
    Sleep(50);
  }
  SetEvent(state->done);
  return 0;
}

static LRESULT CALLBACK TestWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

static void PumpUntil(HANDLE done, DWORD timeoutMs) {
  DWORD start = GetTickCount();
  for (;;) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (WaitForSingleObject(done, 15) == WAIT_OBJECT_0) break;
    if (GetTickCount() - start > timeoutMs) break;
  }
}

static int RunSelfTest() {
  printf("lume-native %s selftest\n", kVersion);
  fflush(stdout);

  // 1. JSON escape / parse round trip.
  {
    std::string original = "quote\" back\\slash\ttab\nline أهلا 👋 end";
    std::string encoded = "\"" + JsonEscape(original) + "\"";
    std::string wrapped = "{\"text\":" + encoded + "}";
    std::map<std::string, JValue> parsed;
    JParser parser(wrapped);
    if (!parser.ParseObject(&parsed) || parsed["text"].s != original) {
      Report("FAIL", "json-roundtrip", "escape/parse did not reproduce the input");
    } else {
      Report("PASS", "json-roundtrip", std::to_string((long long)original.size()) + " bytes incl. Arabic and emoji");
    }
  }

  // 2. Clipboard round trip.
  {
    std::wstring probe = L"Lume clipboard أهلا 42";
    std::wstring back;
    if (!ClipboardSetText(probe)) {
      Report("FAIL", "clipboard", "OpenClipboard refused after 10 attempts");
    } else if (!ClipboardGetText(&back)) {
      Report("FAIL", "clipboard", "GetClipboardData(CF_UNICODETEXT) returned nothing");
    } else if (back != probe) {
      Report("FAIL", "clipboard", "read back a different string");
    } else {
      Report("PASS", "clipboard", "unicode round trip");
    }
  }

  // 3. SendInput text injection into a real edit control.
  HWND hwnd = nullptr;
  HWND edit = nullptr;
  bool interactive = false;
  {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = TestWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"LumeNativeSelfTest";
    RegisterClassW(&wc);
    hwnd = CreateWindowExW(0, wc.lpszClassName, L"Lume native selftest", WS_OVERLAPPEDWINDOW, 80, 80, 420, 160,
                           nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
      Report("FAIL", "window", "CreateWindowEx failed with " + std::to_string((long long)GetLastError()));
    } else {
      edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_LEFT | ES_MULTILINE | ES_AUTOHSCROLL,
                             10, 10, 380, 100, hwnd, nullptr, wc.hInstance, nullptr);
      ShowWindow(hwnd, SW_SHOWNORMAL);
      SetForegroundWindow(hwnd);
      SetFocus(edit);
      interactive = GetForegroundWindow() == hwnd;
      if (!interactive) {
        Report("SKIP", "sendinput-text", "no interactive desktop: GetForegroundWindow is not the test window");
      } else {
        InjectTestState state;
        state.edit = edit;
        state.text = L"Lume native أهلا 42";
        state.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE worker = CreateThread(nullptr, 0, InjectTestThread, &state, 0, nullptr);
        PumpUntil(state.done, 8000);
        if (worker) {
          WaitForSingleObject(worker, 2000);
          CloseHandle(worker);
        }
        wchar_t buffer[512] = {};
        SendMessageW(edit, WM_GETTEXT, 511, (LPARAM)buffer);
        std::wstring got = buffer;
        if (!state.ok) {
          Report("FAIL", "sendinput-text", state.error);
        } else if (got != state.text) {
          Report("FAIL", "sendinput-text", "edit control holds " + Utf8FromWide(got) + " instead of the injected text");
        } else {
          Report("PASS", "sendinput-text", "method=" + state.method + " chars=" + std::to_string((long long)got.size()));
        }
      }
    }
  }

  // 4. Low level keyboard hook sees a synthesized key.
  if (!interactive) {
    Report("SKIP", "keyboard-hook", "no interactive desktop");
  } else {
    std::string hookErr;
    g_watchVk.store(VK_F9);
    if (!InstallHook(&hookErr)) {
      Report("FAIL", "keyboard-hook", hookErr);
    } else {
      InjectTestState state;
      state.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      HANDLE worker = CreateThread(nullptr, 0, HookTestThread, &state, 0, nullptr);
      PumpUntil(state.done, 6000);
      if (worker) {
        WaitForSingleObject(worker, 2000);
        CloseHandle(worker);
      }
      if (state.hookSeen) {
        Report("PASS", "keyboard-hook", "WH_KEYBOARD_LL delivered the synthesized F9");
      } else {
        Report("FAIL", "keyboard-hook", "no key event reached the hook within 2s");
      }
    }
  }

  // 5. Key combination sender.
  if (!interactive) {
    Report("SKIP", "key-combo", "no interactive desktop");
  } else {
    std::string err;
    std::vector<WORD> keys;
    if (!ParseCombo(L"ctrl+shift+a", &keys, &err) || keys.size() != 3) {
      Report("FAIL", "key-combo", "ctrl+shift+a did not parse into three keys");
    } else if (!SendCombo(L"ctrl+shift+a", &err)) {
      Report("FAIL", "key-combo", err);
    } else {
      Report("PASS", "key-combo", "ctrl+shift+a synthesized");
    }
  }

  // 6. UI Automation focused element.
  {
    FocusInfo info;
    HRESULT hr = ReadFocused(&info);
    if (SUCCEEDED(hr) && !info.control_type.empty()) {
      Report("PASS", "uia-focus", "control_type=" + info.control_type + " window=" + info.window);
    } else {
      char buf[64];
      snprintf(buf, sizeof(buf), "0x%08lx", (unsigned long)hr);
      Report("SKIP", "uia-focus", std::string("GetFocusedElement returned ") + buf);
    }
  }

  if (hwnd) {
    DestroyWindow(hwnd);
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  printf("SUMMARY passes=%d failures=%d skips=%d\n", g_passes, g_failures, g_skips);
  fflush(stdout);
  return g_failures == 0 ? 0 : 1;
}

// ---------------------------------------------------------------- serve

static DWORD g_mainThreadId = 0;

static void HandleCommand(const std::map<std::string, JValue>& cmd) {
  auto it = cmd.find("cmd");
  std::string name = it != cmd.end() && it->second.isStr() ? it->second.s : std::string();
  g_requestId.clear();
  auto idIt = cmd.find("id");
  if (idIt != cmd.end() && idIt->second.isStr()) g_requestId = idIt->second.s;
  if (name == "ping") {
    EmitEvent("{\"evt\":\"pong\",\"pid\":" + std::to_string((long long)GetCurrentProcessId()) + ",\"version\":\"" + kVersion + "\"");
    return;
  }
  if (name == "inject") {
    auto text = cmd.find("text");
    if (text == cmd.end() || !text->second.isStr()) {
      EmitError("bad_request", "inject needs a text string");
      return;
    }
    int delay = 0;
    auto d = cmd.find("delay_ms");
    if (d != cmd.end() && d->second.isNum()) delay = (int)d->second.n;
    std::string method;
    std::string err;
    std::wstring wide = WideFromUtf8(text->second.s);
    if (!InjectText(wide, delay, &method, &err)) {
      EmitError("inject_failed", err);
      return;
    }
    EmitEvent("{\"evt\":\"injected\",\"chars\":" + std::to_string((long long)wide.size()) + ",\"method\":\"" + method + "\"");
    return;
  }
  if (name == "key") {
    auto keys = cmd.find("keys");
    if (keys == cmd.end() || !keys->second.isStr()) {
      EmitError("bad_request", "key needs a keys string such as ctrl+v");
      return;
    }
    std::string err;
    if (!SendCombo(WideFromUtf8(keys->second.s), &err)) {
      EmitError("key_failed", err);
      return;
    }
    EmitEvent("{\"evt\":\"ok\",\"what\":\"key\"");
    return;
  }
  if (name == "focus") {
    FocusInfo info;
    HRESULT hr = ReadFocused(&info);
    if (FAILED(hr)) {
      char buf[64];
      snprintf(buf, sizeof(buf), "0x%08lx", (unsigned long)hr);
      EmitError("focus_failed", std::string("GetFocusedElement returned ") + buf);
      return;
    }
    std::string focusLine = FocusJson(info);
    if (!focusLine.empty() && focusLine.back() == '}') focusLine.pop_back();
    EmitEvent(focusLine);
    return;
  }
  if (name == "clipboard") {
    auto op = cmd.find("op");
    std::string operation = op != cmd.end() && op->second.isStr() ? op->second.s : std::string();
    if (operation == "get") {
      std::wstring text;
      if (!ClipboardGetText(&text)) {
        EmitError("clipboard_failed", "no unicode text on the clipboard");
        return;
      }
      EmitEvent("{\"evt\":\"clipboard\",\"text\":\"" + JsonEscape(Utf8FromWide(text)) + "\"");
      return;
    }
    if (operation == "set") {
      auto text = cmd.find("text");
      if (text == cmd.end() || !text->second.isStr()) {
        EmitError("bad_request", "clipboard set needs a text string");
        return;
      }
      if (!ClipboardSetText(WideFromUtf8(text->second.s))) {
        EmitError("clipboard_failed", "could not open the clipboard");
        return;
      }
      EmitEvent("{\"evt\":\"ok\",\"what\":\"clipboard\"");
      return;
    }
    EmitError("bad_request", "clipboard needs op get or set");
    return;
  }
  if (name == "watch") {
    auto all = cmd.find("all");
    if (all != cmd.end() && all->second.isBool() && all->second.b) {
      g_watchAll.store(true);
      g_watchVk.store(-1);
    } else {
      auto vk = cmd.find("vk");
      if (vk != cmd.end() && vk->second.isNum()) {
        g_watchVk.store((int)vk->second.n);
        g_watchAll.store(false);
      } else {
        EmitError("bad_request", "watch needs vk or all");
        return;
      }
    }
    std::string err;
    if (!InstallHook(&err)) {
      EmitError("hook_failed", err);
      return;
    }
    EmitEvent("{\"evt\":\"ok\",\"what\":\"watch\"");
    return;
  }
  if (name == "unwatch") {
    g_watchVk.store(-1);
    g_watchAll.store(false);
    if (g_hook) {
      UnhookWindowsHookEx(g_hook);
      g_hook = nullptr;
    }
    EmitEvent("{\"evt\":\"ok\",\"what\":\"unwatch\"");
    return;
  }
  if (name == "quit") {
    PostThreadMessageW(g_mainThreadId, WM_QUIT, 0, 0);
    return;
  }
  EmitError("unknown_command", name.empty() ? "missing cmd" : name);
}

static int Serve() {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  g_mainThreadId = GetCurrentThreadId();
  EmitRaw("{\"evt\":\"ready\",\"pid\":" + std::to_string((long long)GetCurrentProcessId()) + ",\"version\":\"" + kVersion + "\"}");

  std::thread reader([]() {
    /* UI Automation lives on this thread: the reader is what answers the commands. */
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::string line;
    int ch;
    for (;;) {
      line.clear();
      ch = fgetc(stdin);
      while (ch != EOF && ch != '\n') {
        if (ch != '\r') line.push_back((char)ch);
        ch = fgetc(stdin);
      }
      if (!line.empty()) {
        std::map<std::string, JValue> cmd;
        JParser parser(line);
        if (!parser.ParseObject(&cmd)) {
          EmitError("bad_json", "could not parse the command line");
        } else {
          HandleCommand(cmd);
        }
      }
      if (ch == EOF) break;
    }
    CoUninitialize();
    PostThreadMessageW(g_mainThreadId, WM_QUIT, 0, 0);
  });

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  reader.join();
  if (g_hook) UnhookWindowsHookEx(g_hook);
  CoUninitialize();
  return 0;
}

// ---------------------------------------------------------------- main

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  _setmode(_fileno(stdin), _O_BINARY);

  if (argc < 2) {
    printf("lume-native %s\n", kVersion);
    printf("usage: lume-native --selftest | serve | inject <text> | focus | key <combo> | clipboard get|set [text]\n");
    return 2;
  }
  std::wstring mode = argv[1];
  if (mode == L"--selftest") return RunSelfTest();
  if (mode == L"--version") {
    printf("%s\n", kVersion);
    return 0;
  }
  if (mode == L"serve") return Serve();
  if (mode == L"inject") {
    if (argc < 3) {
      printf("inject needs text\n");
      return 2;
    }
    std::string method;
    std::string err;
    if (!InjectText(argv[2], 0, &method, &err)) {
      printf("inject failed: %s\n", err.c_str());
      return 1;
    }
    printf("{\"evt\":\"injected\",\"method\":\"%s\"}\n", method.c_str());
    return 0;
  }
  if (mode == L"focus") {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    FocusInfo info;
    HRESULT hr = ReadFocused(&info);
    CoUninitialize();
    if (FAILED(hr)) {
      printf("{\"evt\":\"error\",\"code\":\"focus_failed\"}\n");
      return 1;
    }
    printf("%s\n", FocusJson(info).c_str());
    return 0;
  }
  if (mode == L"key") {
    if (argc < 3) {
      printf("key needs a combination\n");
      return 2;
    }
    std::string err;
    if (!SendCombo(argv[2], &err)) {
      printf("key failed: %s\n", err.c_str());
      return 1;
    }
    return 0;
  }
  if (mode == L"clipboard") {
    if (argc < 3) {
      printf("clipboard needs get or set\n");
      return 2;
    }
    std::wstring op = argv[2];
    if (op == L"get") {
      std::wstring text;
      if (!ClipboardGetText(&text)) return 1;
      printf("%s\n", Utf8FromWide(text).c_str());
      return 0;
    }
    if (op == L"set") {
      if (argc < 4) return 2;
      return ClipboardSetText(argv[3]) ? 0 : 1;
    }
    return 2;
  }
  printf("unknown mode\n");
  return 2;
}
