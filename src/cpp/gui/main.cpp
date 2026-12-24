// Retro Player's window (Win32, native controls; everything reachable from the keyboard):
//     Ctrl+O  open a ROM            Enter   play the selected song
//     Ctrl+F  jump to the filter    Escape  stop
//     Ctrl+E  export WAV            Ctrl+Shift+E  export every listed song as WAV to a folder
//     Ctrl+1..9, Ctrl+0  turn track 1..10 off or on    Ctrl+Shift+1..0  solo it    Ctrl+Shift+A  all on
//     Ctrl+T  tempo                 Ctrl+L  loop count and fade out
//     Shift+F10, the Applications key or a right click on a song opens a menu of these actions.
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <thread>

#include "../core/playback.h"
#include "../core/soundset.h"

namespace {

const wchar_t* APP = L"Retro Player";
const char* CONFIG = "retro_player_config.json";

enum : UINT {
    WM_PLAY_STARTED = WM_APP + 1,   // wParam: generation
    WM_PLAY_TICK,                   // wParam: generation, lParam: tenths of a second
    WM_PLAY_ENDED,                  // wParam: generation, lParam: std::string* error
    WM_EXPORT_DONE,                 // lParam: ExportResult*
};

enum Command : int {
    ID_OPEN = 100, ID_EXPORT_WAV, ID_EXPORT_ALL, ID_EXPORT_TRACKS, ID_SETTINGS, ID_EXIT, ID_SWITCH_KEYS,
    ID_PLAY, ID_STOP, ID_FILTER_FOCUS, ID_LOOP, ID_LOOP_COUNT, ID_PLAY_NEXT,
    ID_CONSOLE_MIXER, ID_HQ_MIXER, ID_REVERB, ID_TEMPO, ID_PARTS_ALL,
    ID_CHANNEL_FIRST = 200,   // + index of CHANNEL_MODES
    ID_PART_FIRST = 400,      // + part: turn it off or on
    ID_SOLO_FIRST = 440,      // + part: hear only it
    ID_PART_KEY_FIRST = 500,  // + 0..20: Ctrl+1..Ctrl+9, then Ctrl+F1..Ctrl+F12 (the same, by shortcut)
    ID_SOLO_KEY_FIRST = 530,  // + 0..20: Ctrl+Shift+1..9, then Ctrl+Shift+F1..F12
    ID_COPY_ADDRESS = 300, ID_COPY_NAME, ID_COPY_DETAILS,
    IDC_FILTER = 1000, IDC_SHOW, IDC_LIST, IDC_PLAY, IDC_STOP, IDC_VOLUME, IDC_DETAILS, IDC_STATUS,
    IDC_FILTER_LABEL, IDC_LIST_LABEL, IDC_VOLUME_LABEL, IDC_DETAILS_LABEL, IDC_SHOW_LABEL,
};

struct ChannelMode {
    const char* key;
    const wchar_t* label;
};
const ChannelMode CHANNEL_MODES[] = {
    {"default", L"&Default (as the game is set up)"},
    {"mono", L"&Mono"},
    {"stereo", L"&Stereo"},
    {"earphone1", L"Stereo, earphone &1 (Pokemon Yellow)"},
    {"earphone2", L"Stereo, earphone &2 (Pokemon Yellow)"},
    {"earphone3", L"Stereo, earphone &3 (Pokemon Yellow)"},
};
const int CHANNEL_COUNT = sizeof CHANNEL_MODES / sizeof *CHANNEL_MODES;

struct Column {
    const wchar_t* title;
    int width;
};
const Column COLUMNS[] = {{L"Number", 70}, {L"Name", 240}, {L"Stored at", 110}, {L"Size", 80},
                          {L"Tracks", 60}, {L"Tempo", 60},  {L"Bank", 50},       {L"Plays on", 90}};

struct ExportResult {
    int written = 0, total = 0, silent = 0;   // silent: tracks with no sound, not written
    bool cancelled = false;
    std::string folder;
    std::vector<std::pair<std::string, std::string>> failed;
};

HINSTANCE instance;
HWND window, filter_label, filter_edit, show_label, show_list, list_label, list, play_button, stop_button, volume_label, volume,
    details_label, details, status;
HMENU menu_bar, sound_menu, channels_menu, playback_menu, loops_menu, parts_menu, solo_menu;
HFONT ui_font, mono_font;
HACCEL accelerators;

Json config = Json::object();
std::shared_ptr<SoundSet> data;   // shared with a playback thread still finishing
std::string rom_path;
std::vector<Song*> rows;
std::unique_ptr<Playback> playback;
const Song* now_playing = nullptr;
const Song* last_played = nullptr;
// Tracks or sound channels turned off (bit i: part i), kept from song to song unless the settings
// say otherwise; the tempo belongs to one song (tempo_song) and goes back to 1 for another.
u32 muted_parts = 0;
double tempo = 1.0;
const Song* tempo_song = nullptr;
int generation = 0;
std::atomic<bool> exporting{false};
HWND last_focus = nullptr;   // the control that had the focus when the window was left

std::wstring W(const std::string& s) { return widen(s); }

void set_status(const std::string& text, int part = 0) {
    SendMessageW(status, SB_SETTEXTW, part, (LPARAM)W(text).c_str());
}

void message(const std::string& text, UINT icon = MB_ICONINFORMATION) {
    MessageBoxW(window, W(text).c_str(), APP, MB_OK | icon);
}

bool checked(int id) { return GetMenuState(menu_bar, id, MF_BYCOMMAND) & MF_CHECKED; }
void check(int id, bool on) { CheckMenuItem(menu_bar, id, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED)); }
void radio(int first, int last, int chosen) { CheckMenuRadioItem(menu_bar, first, last, chosen, MF_BYCOMMAND); }
bool enabled(int id) { return !(GetMenuState(menu_bar, id, MF_BYCOMMAND) & (MF_GRAYED | MF_DISABLED)); }

std::string text_of(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring w(n + 1, 0);
    GetWindowTextW(h, &w[0], n + 1);
    w.resize(n);
    return narrow(w);
}

std::string address(u64 value) { return value ? fmt("0x%08llX", (unsigned long long)value) : "-"; }

// ------------------------------------------------------------------ settings

std::string channel_mode() {
    for (int i = 0; i < CHANNEL_COUNT; i++)
        if (checked(ID_CHANNEL_FIRST + i)) return CHANNEL_MODES[i].key;
    return "default";
}

bool setting(const char* key, bool fallback) { return config[key].boolean(fallback); }
std::string setting_text(const char* key, const std::string& fallback) {
    std::string v = trim(config[key].str(fallback));
    return v.empty() ? fallback : v;
}
int loop_count() { return (int)std::max(0LL, std::min(99LL, config["loop_count"].integer(1))); }
int fade_seconds() { return (int)std::max(1LL, std::min(30LL, config["fade_seconds"].integer(8))); }

// How a song ends: `live` playback may loop forever; a WAV file always ends.
void ending(Options& o, bool live) {
    o.loops = live && checked(ID_LOOP) ? 0 : loop_count() + 1;
    o.fade = setting("fade", true);
    o.fade_seconds = fade_seconds();
}

Options sound_settings() {
    Options o;
    o.hq = checked(ID_HQ_MIXER);
    o.reverb = checked(ID_REVERB);
    o.channels = channel_mode();
    return o;
}

// The "Show" list: which kinds of sounds the song list has.
struct ShowKind {
    const char* key;
    const wchar_t* label;
    bool fallback;
};
const ShowKind SHOW_KINDS[] = {{"show_music", L"Music", true},
                               {"show_effects", L"Sound effects", false},
                               {"show_cries", L"Pokemon cries", false}};
const int SHOW_COUNT = 3;
bool shown(int i) { return show_list && ListView_GetCheckState(show_list, i); }
int kind_of(const Song& s) { return s.is_cry ? 2 : s.is_music ? 0 : 1; }

void save_config() {
    config.set("volume", (int)SendMessageW(volume, TBM_GETPOS, 0, 0));
    config.set("loop", checked(ID_LOOP));
    config.set("play_next", checked(ID_PLAY_NEXT));
    for (int i = 0; i < SHOW_COUNT; i++) config.set(SHOW_KINDS[i].key, shown(i));
    config.set("hq", checked(ID_HQ_MIXER));
    config.set("reverb", checked(ID_REVERB));
    config.set("channels", channel_mode());
    std::string text = config.dump(1);
    write_file(user_file(CONFIG), text.data(), text.size());
}

// Earphone modes only for a game that has them (Pokemon Yellow); there, plain Stereo is not one
// of the game's settings. Red and Blue have no stereo at all, nor has the NES.
void update_channel_items() {
    const auto& modes = data ? data->channel_modes : std::vector<std::string>{};
    bool yellow = std::find(modes.begin(), modes.end(), "earphone1") != modes.end();
    bool mono_game = data && data->mono_game;
    std::string chosen = channel_mode();
    for (int i = 0; i < CHANNEL_COUNT; i++) {
        std::string key = CHANNEL_MODES[i].key;
        bool on = key == "default" || key == "mono" ||
                  (yellow ? std::find(modes.begin(), modes.end(), key) != modes.end() : key == "stereo" && !mono_game);
        EnableMenuItem(menu_bar, ID_CHANNEL_FIRST + i, MF_BYCOMMAND | (on ? MF_ENABLED : MF_GRAYED));
        if (!on && key == chosen)
            radio(ID_CHANNEL_FIRST, ID_CHANNEL_FIRST + CHANNEL_COUNT - 1, ID_CHANNEL_FIRST);
    }
}

// ------------------------------------------------------------------ the list

Song* selected() {
    int index = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    return index >= 0 && index < (int)rows.size() ? rows[index] : nullptr;
}

// A multiline edit box asks for every key, Tab included, so Tab and Shift+Tab would never leave
// the details box. It is read-only: let the dialog manager have Tab (and Escape and Enter).
LRESULT CALLBACK keep_tab_moving(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_GETDLGCODE) {
        LRESULT code = DefSubclassProc(hwnd, msg, wp, lp) & ~(DLGC_WANTALLKEYS | DLGC_WANTTAB | DLGC_WANTMESSAGE);
        return code;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, keep_tab_moving, 1);
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void show_details() {
    Song* song = selected();
    if (!song || !data) {
        SetWindowTextW(details, L"");
        return;
    }
    Lines lines;
    try {
        lines = data->describe(*song);
    } catch (const std::exception& e) {
        lines = {song->name, "", e.what()};
    }
    std::string text = join(lines, "\r\n");
    SetWindowTextW(details, W(text).c_str());
}

void fill_list() {
    if (!data) return;
    std::string needle = lower(trim(text_of(filter_edit)));
    bool show[SHOW_COUNT];
    for (int i = 0; i < SHOW_COUNT; i++) show[i] = shown(i);
    Song* keep = selected();
    std::string keep_name = keep ? keep->name : "";
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(list);
    rows.clear();
    std::vector<Song*> sorted;
    for (auto& s : data->songs) sorted.push_back(s.get());
    std::stable_sort(sorted.begin(), sorted.end(), [](Song* a, Song* b) {
        bool na = a->number < 0, nb = b->number < 0;
        if (na != nb) return !na;
        if (a->number != b->number) return a->number < b->number;
        return a->name < b->name;
    });
    int select = -1;
    for (Song* song : sorted) {
        if (!show[kind_of(*song)]) continue;
        if (!needle.empty() && lower(song->name).find(needle) == std::string::npos &&
            needle != std::to_string(song->number))
            continue;
        int row = (int)rows.size();
        std::wstring number = song->number < 0 ? L"" : std::to_wstring(song->number);
        LVITEMW item = {};
        item.mask = LVIF_TEXT;
        item.iItem = row;
        item.pszText = &number[0];
        ListView_InsertItem(list, &item);
        std::string values[] = {song->name,
                                address(song->address),
                                song->size ? thousands(song->size) : "",
                                std::to_string(song->tracks),
                                song->tempo ? std::to_string(song->tempo) : "",
                                song->bank,
                                data->player_name(*song)};
        for (int c = 0; c < 7; c++) {
            std::wstring v = W(values[c]);
            ListView_SetItemText(list, row, c + 1, &v[0]);
        }
        rows.push_back(song);
        if (!keep_name.empty() && song->name == keep_name) select = row;
    }
    if (select < 0 && !rows.empty()) select = 0;
    if (select >= 0) {
        ListView_SetItemState(list, select, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(list, select, FALSE);
    }
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, nullptr, TRUE);
    show_details();
}

// ------------------------------------------------------------------ playback

void stop() {
    if (playback) {
        generation++;
        playback->halt();
        // Usually done in a few ms; the thread finishes on its own if it is still busy.
        playback->wait(1000);
        std::thread([p = playback.release()] { delete p; }).detach();
        set_status("Stopped");
        set_status("", 1);
    }
}

void play(const Song* song = nullptr, bool mute = false) {
    if (!song) song = selected();
    if (!song || !data) return;
    stop();
    if (song != last_played) {
        // another song: its own tempo, and the tracks back on if the settings say so
        if (song != tempo_song && !setting("keep_tempo", false)) tempo = 1.0;
        tempo_song = song;
        if (last_played && setting("reset_parts_song", false)) muted_parts = 0;
    }
    last_played = song;
    Options options = sound_settings();
    ending(options, true);
    options.max_seconds = INFINITY;
    options.mute = muted_parts;
    options.tempo = data->can_tempo(*song) ? tempo : 1.0;
    now_playing = song;
    int gen = ++generation;
    std::shared_ptr<SoundSet> set = data;
    Playback::Events events;
    events.started = [gen](Renderer&) { PostMessageW(window, WM_PLAY_STARTED, gen, 0); };
    events.tick = [gen](double s) { PostMessageW(window, WM_PLAY_TICK, gen, (LPARAM)(s * 10)); };
    events.ended = [gen](const std::string& e) { PostMessageW(window, WM_PLAY_ENDED, gen, (LPARAM) new std::string(e)); };
    playback = std::make_unique<Playback>([set, song, options] { return make_renderer(*set, *song, options); }, options.channels,
                                          events);
    playback->volume = (float)SendMessageW(volume, TBM_GETPOS, 0, 0) / 100.0f;
    playback->mute = mute;
    playback->parts_muted = options.mute;
    playback->tempo = options.tempo;
    set_status("Loading " + song->name + "...");
    set_status("", 1);
    playback->start();
}

// ------------------------------------------------------------------ files

std::wstring filter_string(const std::vector<std::pair<std::wstring, std::wstring>>& filters) {
    std::wstring out;
    for (auto& [label, pattern] : filters) {
        out += label;
        out += L'\0';
        out += pattern;
        out += L'\0';
    }
    out += L'\0';
    return out;
}

std::string open_dialog(const wchar_t* title, const std::wstring& filters) {
    wchar_t file[MAX_PATH * 4] = L"";
    OPENFILENAMEW o = {};
    o.lStructSize = sizeof o;
    o.hwndOwner = window;
    o.lpstrFilter = filters.c_str();
    o.lpstrFile = file;
    o.nMaxFile = MAX_PATH * 4;
    o.lpstrTitle = title;
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_HIDEREADONLY;
    return GetOpenFileNameW(&o) ? narrow(file) : "";
}

std::string save_dialog(const wchar_t* title, const std::string& name, const std::wstring& filters, const wchar_t* ext) {
    std::wstring start = W(name);
    for (wchar_t& c : start)
        if (wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    wchar_t file[MAX_PATH * 4] = L"";
    wcsncpy(file, start.c_str(), MAX_PATH * 4 - 1);
    OPENFILENAMEW o = {};
    o.lStructSize = sizeof o;
    o.hwndOwner = window;
    o.lpstrFilter = filters.c_str();
    o.lpstrFile = file;
    o.nMaxFile = MAX_PATH * 4;
    o.lpstrTitle = title;
    o.lpstrDefExt = ext;
    o.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_HIDEREADONLY;
    return GetSaveFileNameW(&o) ? narrow(file) : "";
}

std::string choose_folder(const std::wstring& title, const std::string& start) {
    std::string out;
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                                (void**)&dialog)))
        return out;
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(title.c_str());
    if (!start.empty()) {
        IShellItem* folder = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(W(start).c_str(), nullptr, IID_IShellItem, (void**)&folder))) {
            dialog->SetFolder(folder);
            folder->Release();
        }
    }
    if (SUCCEEDED(dialog->Show(window))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                out = narrow(path);
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
    return out;
}

// A small dialog built in memory: labelled edit boxes, check boxes and sliders, then OK and
// Cancel. Tab moves through them in order; each edit box and slider has its label just before it,
// which is what a screen reader announces.
struct FormItem {
    enum Kind { Edit, Number, Check, Slider } kind;
    std::wstring label;
    std::wstring text;           // Edit and Number: the value
    bool on = false;             // Check
    int pos = 0, lo = 0, hi = 0; // Slider (and the range of a Number)
    int enabled_by = -1;         // index of a Check that turns this one on and off
    HWND h = nullptr;
};

struct Form {
    std::wstring title;
    std::vector<FormItem> items;
    bool ok = false;
    std::function<std::string(Form&)> check;   // "" or why the values cannot be used
};

void form_enable(HWND dlg, Form& f) {
    for (auto& it : f.items)
        if (it.enabled_by >= 0) {
            bool on = SendMessageW(f.items[it.enabled_by].h, BM_GETCHECK, 0, 0) == BST_CHECKED;
            EnableWindow(it.h, on);
            if (HWND label = GetWindow(it.h, GW_HWNDPREV)) EnableWindow(label, on);
        }
    (void)dlg;
}

INT_PTR CALLBACK form_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    auto* f = (Form*)GetWindowLongPtrW(dlg, DWLP_USER);
    switch (msg) {
        case WM_INITDIALOG: {
            SetWindowLongPtrW(dlg, DWLP_USER, lp);
            f = (Form*)lp;
            SetWindowTextW(dlg, f->title.c_str());
            UINT dpi = GetDpiForWindow(dlg);
            auto px = [dpi](int v) { return MulDiv(v, dpi ? dpi : 96, 96); };
            int m = px(12), w = px(420), y = m, id = 200;
            auto add = [&](const wchar_t* cls, const std::wstring& text, DWORD style, int height, int width = 0, int x = 0,
                           DWORD ex = 0) {
                HWND h = CreateWindowExW(ex, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style, m + x, y, width ? width : w, height,
                                         dlg, (HMENU)(INT_PTR)id++, instance, nullptr);
                SendMessageW(h, WM_SETFONT, (WPARAM)ui_font, TRUE);
                return h;
            };
            for (auto& it : f->items) {
                if (it.kind == FormItem::Check) {
                    it.h = add(L"BUTTON", it.label, WS_TABSTOP | BS_AUTOCHECKBOX, px(24));
                    SendMessageW(it.h, BM_SETCHECK, it.on ? BST_CHECKED : BST_UNCHECKED, 0);
                    y += px(28);
                    continue;
                }
                add(L"STATIC", it.label, SS_LEFT, px(20));
                y += px(22);
                if (it.kind == FormItem::Slider) {
                    it.h = add(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_AUTOTICKS, px(32));
                    SendMessageW(it.h, TBM_SETRANGE, TRUE, MAKELPARAM(it.lo, it.hi));
                    SendMessageW(it.h, TBM_SETPAGESIZE, 0, 1);
                    SendMessageW(it.h, TBM_SETPOS, TRUE, it.pos);
                    y += px(38);
                } else {
                    DWORD style = WS_TABSTOP | ES_AUTOHSCROLL | (it.kind == FormItem::Number ? ES_NUMBER : 0);
                    it.h = add(L"EDIT", it.text, style, px(24), it.kind == FormItem::Number ? px(120) : 0, 0, WS_EX_CLIENTEDGE);
                    y += px(32);
                }
            }
            y += px(4);
            add(L"BUTTON", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, px(28), px(90), w - px(190));
            SetWindowLongPtrW(GetDlgItem(dlg, id - 1), GWLP_ID, IDOK);
            add(L"BUTTON", L"Cancel", WS_TABSTOP, px(28), px(90), w - px(90));
            SetWindowLongPtrW(GetDlgItem(dlg, id - 1), GWLP_ID, IDCANCEL);
            y += px(28) + m;
            RECT r = {0, 0, w + 2 * m, y};
            AdjustWindowRectExForDpi(&r, GetWindowLongW(dlg, GWL_STYLE), FALSE, GetWindowLongW(dlg, GWL_EXSTYLE), dpi);
            RECT owner;
            GetWindowRect(window, &owner);
            int width = r.right - r.left, height = r.bottom - r.top;
            SetWindowPos(dlg, nullptr, owner.left + ((owner.right - owner.left) - width) / 2,
                         owner.top + ((owner.bottom - owner.top) - height) / 2, width, height, SWP_NOZORDER);
            form_enable(dlg, *f);
            SetFocus(f->items.empty() ? GetDlgItem(dlg, IDOK) : f->items[0].h);
            if (!f->items.empty() && f->items[0].kind != FormItem::Check && f->items[0].kind != FormItem::Slider)
                SendMessageW(f->items[0].h, EM_SETSEL, 0, -1);
            return FALSE;
        }
        case WM_COMMAND:
            if (HIWORD(wp) == BN_CLICKED && LOWORD(wp) != IDOK && LOWORD(wp) != IDCANCEL) {
                form_enable(dlg, *f);
                return TRUE;
            }
            if (LOWORD(wp) == IDOK) {
                for (auto& it : f->items) {
                    if (it.kind == FormItem::Check) it.on = SendMessageW(it.h, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    else if (it.kind == FormItem::Slider) it.pos = (int)SendMessageW(it.h, TBM_GETPOS, 0, 0);
                    else it.text = W(text_of(it.h));
                }
                std::string why = f->check ? f->check(*f) : "";
                if (!why.empty()) {
                    MessageBoxW(dlg, W(why).c_str(), APP, MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                f->ok = true;
                EndDialog(dlg, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) {
                EndDialog(dlg, IDCANCEL);
                return TRUE;
            }
            break;
    }
    return FALSE;
}

bool run_form(Form& f) {
    // An empty dialog template; the controls are made in WM_INITDIALOG.
    alignas(4) WORD buffer[64] = {};
    DLGTEMPLATE* t = (DLGTEMPLATE*)buffer;
    t->style = DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_SETFONT;
    t->cx = 270;
    t->cy = 80;
    WORD* p = (WORD*)(t + 1);
    *p++ = 0;   // no menu
    *p++ = 0;   // standard class
    *p++ = 0;   // no title (set later)
    *p++ = 9;   // font size
    for (const wchar_t* c = L"Segoe UI"; *c; c++) *p++ = *c;
    *p++ = 0;
    DialogBoxIndirectParamW(instance, t, window, form_proc, (LPARAM)&f);
    return f.ok;
}

int number_of(const FormItem& it) { return it.text.empty() ? -1 : _wtoi(it.text.c_str()); }

// The Switch keys file: the user's own prod.keys (the program holds no key). Asked for the first
// time a Switch game is opened, and from the File menu; kept in the settings.
bool choose_switch_keys() {
    std::string path = open_dialog(L"Choose your Switch keys file (prod.keys)",
                                   filter_string({{L"Switch keys files (*.keys)", L"*.keys"}, {L"All files", L"*.*"}}));
    if (path.empty()) return false;
    config.set("switch_keys", path);
    save_config();
    switch_keys_path() = path;
    return true;
}

void load_rom(const std::string& path) {
    stop();
    switch_keys_path() = config["switch_keys"].str("");
    set_status("Scanning " + path_name(path) + "...");
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    std::unique_ptr<SoundSet> opened;
    try {
        opened = open_rom(path, [](const std::string& s) { set_status(s); });
    } catch (const NeedsSwitchKeys& e) {
        SetCursor(old);
        set_status(data ? "" : "No ROM loaded");
        std::string text = std::string(e.what()) +
                           "\n\nChoose your keys file now? (It is kept in the settings; File > Switch keys file changes it.)";
        if (MessageBoxW(window, W(text).c_str(), APP, MB_YESNO | MB_ICONQUESTION) == IDYES && choose_switch_keys())
            load_rom(path);
        return;
    } catch (const std::exception& e) {
        SetCursor(old);
        message(std::string("Could not read music from this file.\n\n") + e.what(), MB_ICONERROR);
        set_status(data ? "" : "No ROM loaded");
        return;
    }
    SetCursor(old);
    now_playing = last_played = tempo_song = nullptr;
    tempo = 1.0;
    if (setting("reset_parts_game", true)) muted_parts = 0;
    rows.clear();
    data = std::move(opened);
    rom_path = path;
    config.set("rom", path);
    SetWindowTextW(window, (std::wstring(APP) + L" - " + W(path_name(path))).c_str());
    fill_list();
    update_channel_items();
    set_status(path_name(path) + ": " + (data->log.empty() ? "" : data->log.back()));
    SetFocus(list);
}

void choose_rom() {
    std::wstring roms =
        L"*.gba;*.gbc;*.gb;*.nes;*.sfc;*.smc;*.md;*.gen;*.sms;*.xci;*.nsp;*.z64;*.n64;*.v64;*.nds;*.3ds;*.cci;*.gbs;*.nsf;*.spc;*.sdat;*.brsar;"
        L"*.iso;*.gcm;*.zip";
    std::string path = open_dialog(
        L"Open a ROM or music file",
        filter_string({{L"ROMs and music files", roms},
                       {L"Nintendo DS ROMs and sound archives (*.nds;*.sdat)", L"*.nds;*.sdat"},
                       {L"Nintendo 64 ROMs: Zelda, Super Mario 64 (*.z64;*.n64;*.v64)", L"*.z64;*.n64;*.v64"},
                       {L"GameCube discs (*.iso;*.gcm)", L"*.iso;*.gcm"},
                       {L"Wii sound archives (*.brsar)", L"*.brsar"},
                       {L"Nintendo 3DS ROMs, decrypted (*.3ds;*.cci)", L"*.3ds;*.cci"},
                       {L"Nintendo Switch games (*.xci;*.nsp)", L"*.xci;*.nsp"},
                       {L"MAME arcade sets (*.zip)", L"*.zip"},
                       {L"GBA ROMs (*.gba)", L"*.gba"},
                       {L"Game Boy and Color ROMs (*.gb;*.gbc)", L"*.gb;*.gbc"},
                       {L"NES ROMs (*.nes)", L"*.nes"},
                       {L"Mega Drive and Master System ROMs (*.md;*.gen;*.sms)", L"*.md;*.gen;*.sms"},
                       {L"SNES ROMs (*.sfc;*.smc)", L"*.sfc;*.smc"},
                       {L"Music files (*.gbs;*.nsf;*.spc)", L"*.gbs;*.nsf;*.spc"},
                       {L"All files", L"*.*"}}));
    if (path.empty()) return;
    load_rom(path);
}

// ------------------------------------------------------------------ export

// No sound at all: each channel stays at one level (to within two steps of 16-bit audio). A
// silent channel is not always 0: the Mega Drive's FM channels sit at a level of their own.
bool is_silent(const std::vector<float>& audio) {
    const float step = 2.5f / 32768;
    for (int c = 0; c < 2; c++) {
        float lo = 1e9f, hi = -1e9f;
        for (size_t i = c; i < audio.size(); i += 2) {
            lo = std::min(lo, audio[i]);
            hi = std::max(hi, audio[i]);
            if (hi - lo > step) return false;
        }
    }
    return true;
}

void export_wav() {
    Song* song = selected();
    if (!song) return;
    std::string path = save_dialog(L"Export WAV", song->name + ".wav", filter_string({{L"WAV audio (*.wav)", L"*.wav"}}), L"wav");
    if (path.empty()) return;
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    try {
        // as last heard: the tracks turned off, and the tempo if it was set for this song
        Options o = sound_settings();
        ending(o, false);
        o.mute = muted_parts;
        o.tempo = song == tempo_song && data->can_tempo(*song) ? tempo : 1.0;
        auto r = make_renderer(*data, *song, o);
        std::vector<float> audio = render_all(*r, o.channels);
        if (is_silent(audio)) {
            SetCursor(old);
            message(muted_parts ? "Nothing was saved: with the tracks that are on, this song makes no sound at all "
                                  "(those tracks are empty in this song). Turn other tracks on and export again."
                                : "Nothing was saved: this song makes no sound at all.",
                    MB_ICONWARNING);
            set_status("Not saved: no sound");
            return;
        }
        if (!write_wav(path, audio, r->rate)) throw Error("Could not write " + path);
        SetCursor(old);
        set_status(fmt("Wrote %s: %.0f seconds at %d Hz", path_name(path).c_str(), audio.size() / 2.0 / r->rate, r->rate));
    } catch (const std::exception& e) {
        SetCursor(old);
        message(e.what());
    }
}

// A name as a file or folder name: characters Windows does not allow become _.
std::string file_name_for(const std::string& name) {
    std::string base;
    for (char c : name) base += (c > 0 && c < 32) || strchr("\\/:*?\"<>|", c) ? '_' : c;
    base = trim(base);
    while (!base.empty() && (base.back() == '.' || base.back() == ' ')) base.pop_back();
    return base.empty() ? "song" : base;
}

// The selected song's tracks, one WAV file each (that track alone), into a folder named after the
// song inside the chosen folder. Same start, same tempo: they line up when played together.
void export_tracks() {
    Song* song = selected();
    if (!song || !data || exporting) return;
    std::vector<std::string> names = data->parts(*song);
    if (names.size() < 2) {
        message("This song has only one track (or sound channel), so there is nothing to split: use Export WAV.");
        return;
    }
    std::string parent = choose_folder(W(fmt("Choose the folder for the %zu tracks of %s (a folder named after the song is made in it)",
                                             names.size(), song->name.c_str())),
                                       config["tracks_folder"].str(config["wav_folder"].str("")));
    if (parent.empty()) return;
    config.set("tracks_folder", parent);
    std::string folder = path_join(parent, file_name_for(song->name));
    CreateDirectoryW(W(folder).c_str(), nullptr);
    DWORD attr = GetFileAttributesW(W(folder).c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        message("Could not make the folder " + folder);
        return;
    }
    stop();
    Options options = sound_settings();
    ending(options, false);
    options.tempo = song == tempo_song && data->can_tempo(*song) ? tempo : 1.0;
    exporting = true;
    std::shared_ptr<SoundSet> set = data;
    const Song* chosen = song;
    std::thread([chosen, names, folder, options, set] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IProgressDialog* progress = nullptr;
        CoCreateInstance(CLSID_ProgressDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IProgressDialog, (void**)&progress);
        if (progress) {
            progress->SetTitle(APP);
            progress->SetLine(1, W(fmt("Exporting the %zu tracks of %s...", names.size(), chosen->name.c_str())).c_str(),
                              FALSE, nullptr);
            progress->StartProgressDialog(window, nullptr, PROGDLG_NORMAL | PROGDLG_AUTOTIME, nullptr);
        }
        auto* result = new ExportResult;
        result->total = (int)names.size();
        result->folder = folder;
        u32 all = names.size() >= 32 ? 0xFFFFFFFFu : (1u << names.size()) - 1;
        for (size_t i = 0; i < names.size(); i++) {
            if (progress && progress->HasUserCancelled()) {
                result->cancelled = true;
                break;
            }
            if (progress) {
                progress->SetProgress((DWORD)i, (DWORD)names.size());
                progress->SetLine(2, W(fmt("%zu of %zu: %s", i + 1, names.size(), names[i].c_str())).c_str(), FALSE,
                                  nullptr);
            }
            std::string file = fmt("%02zu ", i + 1) + file_name_for(names[i]) + ".wav";
            try {
                Options o = options;
                o.mute = all & ~(1u << i);   // this track alone
                auto r = make_renderer(*set, *chosen, o);
                std::vector<float> audio = render_all(*r, o.channels);
                if (is_silent(audio)) {   // a track this song does not use: no file
                    result->silent++;
                    continue;
                }
                if (!write_wav(path_join(folder, file), audio, r->rate)) throw Error("could not write the file");
                result->written++;
            } catch (const std::exception& e) {
                result->failed.push_back({names[i], e.what()});
            }
        }
        if (progress) {
            progress->StopProgressDialog();
            progress->Release();
        }
        CoUninitialize();
        PostMessageW(window, WM_EXPORT_DONE, 0, (LPARAM)result);
    }).detach();
}

// Every song in the list (as filtered), one WAV file each, into a folder. Rendering runs on a
// thread; the progress window can cancel it between songs.
void export_all_wav() {
    if (rows.empty()) {
        message("The song list is empty.");
        return;
    }
    if (exporting) return;
    std::vector<const Song*> songs(rows.begin(), rows.end());
    std::string folder = choose_folder(W(fmt("Choose the folder for %zu WAV files", songs.size())),
                                       config["wav_folder"].str(""));
    if (folder.empty()) return;
    config.set("wav_folder", folder);
    stop();
    // every song as the game has it: all tracks, its own tempo
    Options options = sound_settings();
    ending(options, false);
    struct Naming {
        bool split, numbers;
        std::string music, effects, cries;
    } naming{setting("split_folders", true), setting("number_names", false), setting_text("folder_music", "Music"),
             setting_text("folder_effects", "Sound effects"), setting_text("folder_cries", "Cries")};
    exporting = true;
    std::shared_ptr<SoundSet> set = data;
    std::thread([songs, folder, options, set, naming] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IProgressDialog* progress = nullptr;
        CoCreateInstance(CLSID_ProgressDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IProgressDialog, (void**)&progress);
        if (progress) {
            progress->SetTitle(APP);
            progress->SetLine(1, W(fmt("Exporting %zu songs as WAV...", songs.size())).c_str(), FALSE, nullptr);
            progress->StartProgressDialog(window, nullptr, PROGDLG_NORMAL | PROGDLG_AUTOTIME, nullptr);
        }
        auto* result = new ExportResult;
        result->total = (int)songs.size();
        result->folder = folder;
        std::vector<std::string> used;
        for (size_t i = 0; i < songs.size(); i++) {
            if (progress && progress->HasUserCancelled()) {
                result->cancelled = true;
                break;
            }
            const Song* song = songs[i];
            if (progress) {
                progress->SetProgress((DWORD)i, (DWORD)songs.size());
                progress->SetLine(2, W(fmt("%zu of %zu: %s", i + 1, songs.size(), song->name.c_str())).c_str(), FALSE,
                                  nullptr);
            }
            std::string base = file_name_for(song->name);
            if (naming.numbers && song->number >= 0) base = std::to_string(song->number) + " " + base;
            std::string where = folder;
            if (naming.split) {
                where = path_join(folder, song->is_cry ? naming.cries : song->is_music ? naming.music : naming.effects);
                CreateDirectoryW(W(where).c_str(), nullptr);
            }
            std::string name = base;
            for (int n = 2; std::find(used.begin(), used.end(), lower(path_join(where, name))) != used.end(); n++)
                name = base + fmt(" (%d)", n);
            used.push_back(lower(path_join(where, name)));
            try {
                Options o = options;
                auto r = make_renderer(*set, *song, o);
                std::vector<float> audio = render_all(*r, o.channels);
                if (!write_wav(path_join(where, name + ".wav"), audio, r->rate)) throw Error("could not write the file");
                result->written++;
            } catch (const std::exception& e) {   // one bad song does not stop the rest
                result->failed.push_back({song->name, e.what()});
            }
        }
        if (progress) {
            progress->StopProgressDialog();
            progress->Release();
        }
        CoUninitialize();
        PostMessageW(window, WM_EXPORT_DONE, 0, (LPARAM)result);
    }).detach();
}

void copy_text(const std::string& text) {
    std::wstring w = W(text);
    if (!OpenClipboard(window)) return;
    EmptyClipboard();
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
    if (h) {
        memcpy(GlobalLock(h), w.c_str(), (w.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(h);
        SetClipboardData(CF_UNICODETEXT, h);
    }
    CloseClipboard();
    set_status("Copied to the clipboard");
}

void on_sound() {
    if (playback && now_playing) play(now_playing);           // apply the change to what is playing
}

// ------------------------------------------------------------------ loops, tempo, tracks, settings

void loop_settings() {
    Form f;
    f.title = L"Loops and fade out";
    FormItem count{FormItem::Number, L"How many times the song &loops (0: it plays once and stops at the loop):"};
    count.text = std::to_wstring(loop_count());
    count.lo = 0, count.hi = 99;
    FormItem fade{FormItem::Check, L"&Fade out at the end"};
    fade.on = setting("fade", true);
    FormItem length{FormItem::Slider, L"Fade out &length, in seconds:"};
    length.lo = 1, length.hi = 30, length.pos = fade_seconds();
    length.enabled_by = 1;
    f.items = {count, fade, length};
    f.check = [](Form& f) -> std::string {
        int n = number_of(f.items[0]);
        return n < 0 || n > 99 ? "Type a number of loops from 0 to 99." : "";
    };
    if (!run_form(f)) return;
    config.set("loop_count", number_of(f.items[0]));
    config.set("fade", f.items[1].on);
    config.set("fade_seconds", f.items[2].pos);
    int n = number_of(f.items[0]);
    std::string text = n == 0 ? "Plays once" : n == 1 ? "Loops once" : fmt("Loops %d times", n);
    text += f.items[1].on ? fmt(", then fades out over %d seconds", f.items[2].pos) : ", then stops";
    if (checked(ID_LOOP)) text += " (Loop forever is on: this is for WAV files and when it is turned off)";
    set_status(text);
}

// The song the Tempo and Tracks menus are about: the one playing, else the selected one.
const Song* current_song() {
    if (playback && now_playing) return now_playing;
    return selected();
}

void tempo_settings() {
    const Song* song = current_song();
    if (!song || !data) return;
    if (!data->can_tempo(*song)) {
        message("The tempo of this song cannot be changed: its sound is a recording (a stream or a sample), or the "
                "game's own sound code runs it.");
        return;
    }
    Form f;
    f.title = L"Tempo";
    FormItem percent{FormItem::Number, W("&Tempo of " + song->name + " in percent (100 is its own speed; 25 to 400):")};
    percent.text = std::to_wstring((int)std::lround((song == tempo_song ? tempo : 1.0) * 100));
    f.items = {percent};
    f.check = [](Form& f) -> std::string {
        int n = number_of(f.items[0]);
        return n < 25 || n > 400 ? "Type a tempo from 25 to 400 percent." : "";
    };
    if (!run_form(f)) return;
    tempo = number_of(f.items[0]) / 100.0;
    tempo_song = song;
    if (playback && now_playing == song) playback->tempo = tempo;
    set_status(fmt("Tempo %d %% for ", number_of(f.items[0])) + song->name);
}

std::vector<std::string> current_parts() {
    const Song* song = current_song();
    return song && data ? data->parts(*song) : std::vector<std::string>{};
}

void apply_parts(const std::string& said) {
    if (playback) playback->parts_muted = muted_parts;
    set_status(said);
}

void toggle_part(int i) {
    auto names = current_parts();
    if (i < 0 || i >= (int)names.size()) return;
    muted_parts ^= 1u << i;
    apply_parts(names[i] + (muted_parts >> i & 1 ? " off" : " on"));
}

void solo_part(int i) {
    auto names = current_parts();
    if (i < 0 || i >= (int)names.size()) return;
    u32 only = ~(1u << i);
    // the same solo again turns everything back on
    if (muted_parts == only) {
        muted_parts = 0;
        apply_parts("All tracks on");
    } else {
        muted_parts = only;
        apply_parts("Only " + names[i]);
    }
}

void all_parts_on() {
    muted_parts = 0;
    apply_parts("All tracks on");
}

void fill_parts_menu() {
    // RemoveMenu: the Solo submenu is taken out, not destroyed
    while (GetMenuItemCount(parts_menu) > 0) RemoveMenu(parts_menu, 0, MF_BYPOSITION);
    while (GetMenuItemCount(solo_menu) > 0) DeleteMenu(solo_menu, 0, MF_BYPOSITION);
    auto names = current_parts();
    if (names.empty()) {
        AppendMenuW(parts_menu, MF_STRING | MF_GRAYED, 0, L"(this song's tracks cannot be turned off)");
        return;
    }
    for (size_t i = 0; i < names.size(); i++) {
        std::wstring label = W(names[i]);
        if (i < 9) label = L"&" + std::to_wstring(i + 1) + L" " + label + L"\tCtrl+" + std::to_wstring(i + 1);
        else if (i < 21) label = std::to_wstring(i + 1) + L" " + label + L"\tCtrl+F" + std::to_wstring(i - 8);
        else label = std::to_wstring(i + 1) + L" " + label;
        AppendMenuW(parts_menu, MF_STRING | (muted_parts >> i & 1 ? MF_UNCHECKED : MF_CHECKED), ID_PART_FIRST + i, label.c_str());
        std::wstring solo = W(names[i]);
        if (i < 9) solo = L"&" + std::to_wstring(i + 1) + L" " + solo + L"\tCtrl+Shift+" + std::to_wstring(i + 1);
        else if (i < 21) solo = std::to_wstring(i + 1) + L" " + solo + L"\tCtrl+Shift+F" + std::to_wstring(i - 8);
        else solo = std::to_wstring(i + 1) + L" " + solo;
        AppendMenuW(solo_menu, MF_STRING | (muted_parts == ~(1u << i) ? MF_CHECKED : 0), ID_SOLO_FIRST + i, solo.c_str());
    }
    AppendMenuW(parts_menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(parts_menu, MF_POPUP, (UINT_PTR)solo_menu, L"&Solo (hear only one)");
    AppendMenuW(parts_menu, MF_STRING, ID_PARTS_ALL, L"Turn &all back on\tCtrl+Shift+A");
}

void program_settings() {
    Form f;
    f.title = L"Settings";
    auto check = [](const wchar_t* label, const char* key, bool fallback) {
        FormItem it{FormItem::Check, label};
        it.on = setting(key, fallback);
        return it;
    };
    auto text = [](const wchar_t* label, const char* key, const char* fallback) {
        FormItem it{FormItem::Edit, label};
        it.text = W(setting_text(key, fallback));
        it.enabled_by = 0;
        return it;
    };
    f.items = {check(L"When exporting all listed songs, put music, sound &effects and cries in folders of their own",
                     "split_folders", true),
               text(L"Name of the &music folder:", "folder_music", "Music"),
               text(L"Name of the sound effects f&older:", "folder_effects", "Sound effects"),
               text(L"Name of the &cries folder (Pokemon):", "folder_cries", "Cries"),
               check(L"Put the song &number in front of exported file names", "number_names", false),
               check(L"Turn all &tracks back on when another song plays", "reset_parts_song", false),
               check(L"Turn all tracks back on when another &game is opened", "reset_parts_game", true),
               check(L"&Keep the tempo when another song plays", "keep_tempo", false),
               check(L"Open the last &ROM when the program starts", "open_last", true)};
    f.check = [](Form& f) -> std::string {
        for (int i = 1; i <= 3; i++) {
            std::string name = trim(narrow(f.items[i].text));
            if (name.find_first_of("\\/:*?\"<>|") != std::string::npos)
                return "A folder name cannot have any of these: \\ / : * ? \" < > |";
        }
        return "";
    };
    if (!run_form(f)) return;
    const char* keys[] = {"split_folders", "folder_music", "folder_effects", "folder_cries", "number_names",
                          "reset_parts_song", "reset_parts_game", "keep_tempo", "open_last"};
    for (size_t i = 0; i < f.items.size(); i++) {
        if (f.items[i].kind == FormItem::Check) config.set(keys[i], f.items[i].on);
        else config.set(keys[i], trim(narrow(f.items[i].text)));
    }
    save_config();
    set_status("Settings saved");
}

// ------------------------------------------------------------------ menus

void context_menu(int x, int y) {
    int index;
    if (x == -1 && y == -1) {
        // Opened from the keyboard: put the menu on the selected row.
        index = ListView_GetNextItem(list, -1, LVNI_SELECTED);
        if (index < 0) return;
        RECT r;
        ListView_GetItemRect(list, index, &r, LVIR_BOUNDS);
        POINT pt = {r.left + 20, r.bottom};
        ClientToScreen(list, &pt);
        x = pt.x;
        y = pt.y;
    } else {
        // Opened with the mouse: act on the row under the pointer.
        LVHITTESTINFO hit = {};
        hit.pt = {x, y};
        ScreenToClient(list, &hit.pt);
        index = ListView_HitTest(list, &hit);
        if (index >= 0) ListView_SetItemState(list, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    Song* song = selected();
    if (!song) return;
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_PLAY, L"&Play");
    AppendMenuW(m, MF_STRING | (playback ? 0 : MF_GRAYED), ID_STOP, L"&Stop");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EXPORT_WAV, L"Export &WAV...");
    AppendMenuW(m, MF_STRING, ID_EXPORT_TRACKS, L"Export each &track as WAV to a folder...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (song->address ? 0 : MF_GRAYED), ID_COPY_ADDRESS, L"Copy &address");
    AppendMenuW(m, MF_STRING, ID_COPY_NAME, L"Copy &name");
    AppendMenuW(m, MF_STRING, ID_COPY_DETAILS, L"Copy &details");
    int chosen = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, x, y, 0, window, nullptr);
    DestroyMenu(m);
    if (chosen) SendMessageW(window, WM_COMMAND, chosen, 0);
}

void build_menu() {
    menu_bar = CreateMenu();
    HMENU file = CreatePopupMenu();
    AppendMenuW(file, MF_STRING, ID_OPEN, L"&Open ROM...\tCtrl+O");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, ID_EXPORT_WAV, L"Export &WAV...\tCtrl+E");
    AppendMenuW(file, MF_STRING, ID_EXPORT_TRACKS, L"Export each &track of the selected song as WAV to a folder...\tCtrl+Shift+T");
    AppendMenuW(file, MF_STRING, ID_EXPORT_ALL, L"Export a&ll listed songs as WAV to a folder...\tCtrl+Shift+E");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, ID_SETTINGS, L"&Settings...");
    AppendMenuW(file, MF_STRING, ID_SWITCH_KEYS, L"Switch &keys file (prod.keys)...");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, ID_EXIT, L"E&xit");
    AppendMenuW(menu_bar, MF_POPUP, (UINT_PTR)file, L"&File");

    playback_menu = CreatePopupMenu();
    AppendMenuW(playback_menu, MF_STRING, ID_PLAY, L"&Play selected song\tCtrl+P");
    AppendMenuW(playback_menu, MF_STRING, ID_STOP, L"&Stop\tCtrl+S");
    AppendMenuW(playback_menu, MF_STRING, ID_FILTER_FOCUS, L"Go to &filter");
    AppendMenuW(playback_menu, MF_SEPARATOR, 0, nullptr);
    loops_menu = CreatePopupMenu();
    AppendMenuW(loops_menu, MF_STRING, ID_LOOP_COUNT, L"Loop &count and fade out...\tCtrl+L");
    AppendMenuW(loops_menu, MF_STRING, ID_LOOP, L"Loop &forever (while playing)");
    AppendMenuW(playback_menu, MF_POPUP, (UINT_PTR)loops_menu, L"&Loops");
    AppendMenuW(playback_menu, MF_STRING, ID_PLAY_NEXT, L"Play the &next song when one ends (when Loop forever is off)");
    AppendMenuW(menu_bar, MF_POPUP, (UINT_PTR)playback_menu, L"&Playback");

    sound_menu = CreatePopupMenu();
    AppendMenuW(sound_menu, MF_STRING, ID_CONSOLE_MIXER, L"&Console mixer (the game's own sound, as the console makes it)");
    AppendMenuW(sound_menu, MF_STRING, ID_HQ_MIXER, L"&High quality mixer (48 kHz)");
    AppendMenuW(sound_menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(sound_menu, MF_STRING, ID_REVERB, L"Game &reverb");
    AppendMenuW(sound_menu, MF_SEPARATOR, 0, nullptr);
    channels_menu = CreatePopupMenu();
    for (int i = 0; i < CHANNEL_COUNT; i++) AppendMenuW(channels_menu, MF_STRING, ID_CHANNEL_FIRST + i, CHANNEL_MODES[i].label);
    AppendMenuW(sound_menu, MF_POPUP, (UINT_PTR)channels_menu, L"&Audio channels");
    AppendMenuW(sound_menu, MF_SEPARATOR, 0, nullptr);
    parts_menu = CreatePopupMenu();
    solo_menu = CreatePopupMenu();
    AppendMenuW(sound_menu, MF_POPUP, (UINT_PTR)parts_menu, L"&Tracks (turn off, solo)");
    AppendMenuW(sound_menu, MF_STRING, ID_TEMPO, L"Te&mpo...\tCtrl+T");
    AppendMenuW(menu_bar, MF_POPUP, (UINT_PTR)sound_menu, L"&Sound");
    SetMenu(window, menu_bar);

    check(ID_LOOP, config["loop"].boolean(true));
    check(ID_PLAY_NEXT, config["play_next"].boolean(false));
    radio(ID_CONSOLE_MIXER, ID_HQ_MIXER, config["hq"].boolean(false) ? ID_HQ_MIXER : ID_CONSOLE_MIXER);
    check(ID_REVERB, config["reverb"].boolean(true));
    std::string chosen = config["channels"].str("default");
    int pick = 0;
    for (int i = 0; i < CHANNEL_COUNT; i++)
        if (chosen == CHANNEL_MODES[i].key) pick = i;
    radio(ID_CHANNEL_FIRST, ID_CHANNEL_FIRST + CHANNEL_COUNT - 1, ID_CHANNEL_FIRST + pick);

    std::vector<ACCEL> keys = {
        {FVIRTKEY | FCONTROL, 'O', ID_OPEN},
        {FVIRTKEY | FCONTROL, 'E', ID_EXPORT_WAV},
        {FVIRTKEY | FCONTROL | FSHIFT, 'E', ID_EXPORT_ALL},
        {FVIRTKEY | FCONTROL, 'P', ID_PLAY},
        {FVIRTKEY | FCONTROL, 'S', ID_STOP},
        {FVIRTKEY | FCONTROL, VK_OEM_PERIOD, ID_STOP},
        {FVIRTKEY | FCONTROL, 'F', ID_FILTER_FOCUS},
        {FVIRTKEY, VK_ESCAPE, ID_STOP},
        {FVIRTKEY | FCONTROL, 'T', ID_TEMPO},
        {FVIRTKEY | FCONTROL | FSHIFT, 'T', ID_EXPORT_TRACKS},
        {FVIRTKEY | FCONTROL, 'L', ID_LOOP_COUNT},
        {FVIRTKEY | FCONTROL | FSHIFT, 'A', ID_PARTS_ALL},
    };
    // tracks 1-9: Ctrl+1..9; 10-21: Ctrl+F1..F12 (Windows keeps Ctrl+Shift+0 for the keyboard
    // layout); Ctrl+0 still turns track 10 on and off. With Shift: solo.
    for (int i = 0; i < 21; i++) {
        WORD key = (WORD)(i < 9 ? '1' + i : VK_F1 + (i - 9));
        keys.push_back({FVIRTKEY | FCONTROL, key, (WORD)(ID_PART_KEY_FIRST + i)});
        keys.push_back({FVIRTKEY | FCONTROL | FSHIFT, key, (WORD)(ID_SOLO_KEY_FIRST + i)});
    }
    keys.push_back({FVIRTKEY | FCONTROL, '0', (WORD)(ID_PART_KEY_FIRST + 9)});
    accelerators = CreateAcceleratorTableW(keys.data(), (int)keys.size());
}

// ------------------------------------------------------------------ the window

HWND make(const wchar_t* cls, const wchar_t* text, DWORD style, int id, DWORD ex = 0) {
    HWND h = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, window, (HMENU)(INT_PTR)id,
                             instance, nullptr);
    SendMessageW(h, WM_SETFONT, (WPARAM)ui_font, TRUE);
    return h;
}

void layout() {
    RECT rc;
    GetClientRect(window, &rc);
    RECT sr;
    SendMessageW(status, WM_SIZE, 0, 0);
    GetWindowRect(status, &sr);
    int width = rc.right, height = rc.bottom - (sr.bottom - sr.top);
    int parts[2] = {width * 3 / 4, -1};
    SendMessageW(status, SB_SETPARTS, 2, (LPARAM)parts);
    UINT dpi = GetDpiForWindow(window);
    auto px = [dpi](int v) { return MulDiv(v, dpi ? dpi : 96, 96); };
    int m = px(8), line = px(24), y = m;
    MoveWindow(filter_label, m, y + px(4), px(90), px(20), TRUE);
    MoveWindow(filter_edit, m + px(96), y, width - 2 * m - px(96), line, TRUE);
    y += line + m;
    MoveWindow(show_label, m, y + px(4), px(90), px(20), TRUE);
    MoveWindow(show_list, m + px(96), y, width - 2 * m - px(96), line + px(4), TRUE);
    ListView_SetColumnWidth(show_list, 0, px(150));
    y += line + px(4) + m;
    MoveWindow(list_label, m, y, px(200), px(20), TRUE);
    y += px(20);
    int rest = height - y - m - (line + m) - px(20) - m;
    int list_h = rest * 3 / 5, details_h = rest - list_h;
    MoveWindow(list, m, y, width - 2 * m, list_h, TRUE);
    y += list_h + m;
    MoveWindow(play_button, m, y, px(80), line + px(4), TRUE);
    MoveWindow(stop_button, m + px(86), y, px(80), line + px(4), TRUE);
    MoveWindow(volume_label, m + px(186), y + px(5), px(60), px(20), TRUE);
    MoveWindow(volume, m + px(250), y, px(160), line + px(4), TRUE);
    y += line + m;
    MoveWindow(details_label, m, y, px(300), px(20), TRUE);
    y += px(20);
    MoveWindow(details, m, y, width - 2 * m, std::max(px(40), details_h), TRUE);
}

void create_controls() {
    filter_label = make(L"STATIC", L"&Filter songs:", 0, IDC_FILTER_LABEL);
    filter_edit = make(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, IDC_FILTER, WS_EX_CLIENTEDGE);
    // "Show": a list with a check box for each kind of sound (Space checks it)
    show_label = make(L"STATIC", L"S&how:", 0, IDC_SHOW_LABEL);
    show_list = make(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_LIST | LVS_SINGLESEL | LVS_SHOWSELALWAYS, IDC_SHOW,
                     WS_EX_CLIENTEDGE);
    ListView_SetExtendedListViewStyle(show_list, LVS_EX_CHECKBOXES);
    for (int i = 0; i < SHOW_COUNT; i++) {
        LVITEMW item = {};
        item.mask = LVIF_TEXT;
        item.iItem = i;
        item.pszText = (LPWSTR)SHOW_KINDS[i].label;
        ListView_InsertItem(show_list, &item);
        ListView_SetCheckState(show_list, i, config[SHOW_KINDS[i].key].boolean(SHOW_KINDS[i].fallback));
    }
    ListView_SetItemState(show_list, 0, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
    list_label = make(L"STATIC", L"&Songs:", 0, IDC_LIST_LABEL);
    list = make(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS, IDC_LIST, WS_EX_CLIENTEDGE);
    ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    for (int i = 0; i < 8; i++) {
        LVCOLUMNW c = {};
        c.mask = LVCF_TEXT | LVCF_WIDTH;
        c.pszText = (LPWSTR)COLUMNS[i].title;
        c.cx = MulDiv(COLUMNS[i].width, GetDpiForWindow(window), 96);
        ListView_InsertColumn(list, i, &c);
    }
    play_button = make(L"BUTTON", L"&Play", WS_TABSTOP | BS_PUSHBUTTON, IDC_PLAY);
    stop_button = make(L"BUTTON", L"S&top", WS_TABSTOP | BS_PUSHBUTTON, IDC_STOP);
    volume_label = make(L"STATIC", L"&Volume:", 0, IDC_VOLUME_LABEL);
    volume = make(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS, IDC_VOLUME);
    SendMessageW(volume, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    SendMessageW(volume, TBM_SETPAGESIZE, 0, 10);
    SendMessageW(volume, TBM_SETPOS, TRUE, (LPARAM)config["volume"].integer(80));
    details_label = make(L"STATIC", L"&Details of the selected song:", 0, IDC_DETAILS_LABEL);
    details = make(L"EDIT", L"", WS_TABSTOP | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL,
                   IDC_DETAILS, WS_EX_CLIENTEDGE);
    SendMessageW(details, WM_SETFONT, (WPARAM)mono_font, TRUE);
    SetWindowSubclass(details, keep_tab_moving, 1, 0);
    status = CreateWindowExW(0, STATUSCLASSNAMEW, L"", WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP, 0, 0, 0, 0, window,
                             (HMENU)IDC_STATUS, instance, nullptr);
    SendMessageW(status, WM_SETFONT, (WPARAM)ui_font, TRUE);
}

void on_command(int id, int code, HWND from) {
    if (id >= ID_PART_FIRST && id < ID_PART_FIRST + 32) return toggle_part(id - ID_PART_FIRST);
    if (id >= ID_SOLO_FIRST && id < ID_SOLO_FIRST + 32) return solo_part(id - ID_SOLO_FIRST);
    if (id >= ID_PART_KEY_FIRST && id < ID_PART_KEY_FIRST + 21) return toggle_part(id - ID_PART_KEY_FIRST);
    if (id >= ID_SOLO_KEY_FIRST && id < ID_SOLO_KEY_FIRST + 21) return solo_part(id - ID_SOLO_KEY_FIRST);
    if (id >= ID_CHANNEL_FIRST && id < ID_CHANNEL_FIRST + CHANNEL_COUNT) {
        if (!enabled(id)) return;
        radio(ID_CHANNEL_FIRST, ID_CHANNEL_FIRST + CHANNEL_COUNT - 1, id);
        on_sound();
        return;
    }
    switch (id) {
        case ID_OPEN: choose_rom(); break;
        case ID_SETTINGS: program_settings(); break;
        case ID_SWITCH_KEYS: choose_switch_keys(); break;
        case ID_LOOP_COUNT: loop_settings(); break;
        case ID_TEMPO: tempo_settings(); break;
        case ID_PARTS_ALL: all_parts_on(); break;
        case ID_EXPORT_WAV: export_wav(); break;
        case ID_EXPORT_ALL: export_all_wav(); break;
        case ID_EXPORT_TRACKS: export_tracks(); break;
        case ID_EXIT: SendMessageW(window, WM_CLOSE, 0, 0); break;
        case ID_PLAY: case IDC_PLAY: play(); break;
        case ID_STOP: case IDC_STOP: stop(); break;
        case ID_FILTER_FOCUS: SetFocus(filter_edit); break;
        case ID_LOOP: check(ID_LOOP, !checked(ID_LOOP)); break;
        case ID_PLAY_NEXT: check(ID_PLAY_NEXT, !checked(ID_PLAY_NEXT)); break;
        case ID_CONSOLE_MIXER: case ID_HQ_MIXER: radio(ID_CONSOLE_MIXER, ID_HQ_MIXER, id); on_sound(); break;
        case ID_REVERB: check(ID_REVERB, !checked(ID_REVERB)); on_sound(); break;
        case ID_COPY_ADDRESS: if (Song* s = selected()) copy_text(address(s->address)); break;
        case ID_COPY_NAME: if (Song* s = selected()) copy_text(s->name); break;
        case ID_COPY_DETAILS: copy_text(text_of(details)); break;
        case IDC_FILTER: if (code == EN_CHANGE) fill_list(); break;
        case IDOK:   // Enter (the window's keyboard handling sends it): play from the list
            if (GetFocus() == list) play();
            else if (GetFocus() == play_button) play();
            else if (GetFocus() == stop_button) stop();
            break;
        case IDCANCEL: stop(); break;
    }
    (void)from;
}

LRESULT CALLBACK window_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_SIZE: layout(); return 0;
        case WM_GETMINMAXINFO: ((MINMAXINFO*)lp)->ptMinTrackSize = {500, 400}; return 0;
        case WM_COMMAND: on_command(LOWORD(wp), HIWORD(wp), (HWND)lp); return 0;
        case WM_ACTIVATE:
            // As a dialog does: remember the focused control when another window (a dialog, another
            // program) takes over, and give the focus back to it on return. Otherwise the window
            // itself gets it, and Shift+Tab has nowhere to start from.
            if (LOWORD(wp) == WA_INACTIVE) {
                HWND f = GetFocus();
                if (f && IsChild(window, f)) last_focus = f;
            } else if (!HIWORD(wp)) {
                HWND f = last_focus && IsWindow(last_focus) && IsWindowEnabled(last_focus) && IsWindowVisible(last_focus)
                             ? last_focus
                             : (data ? list : filter_edit);
                SetFocus(f);
                return 0;
            }
            break;
        case WM_SETFOCUS:
            // the window itself never keeps the focus: hand it to the control
            SetFocus(last_focus && IsWindow(last_focus) ? last_focus : (data ? list : filter_edit));
            return 0;
        case WM_INITMENUPOPUP:
            if ((HMENU)wp == parts_menu || (HMENU)wp == solo_menu) {
                if ((HMENU)wp == parts_menu) fill_parts_menu();
                return 0;
            }
            break;
        case WM_CONTEXTMENU:
            if ((HWND)wp == list) {
                context_menu(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                return 0;
            }
            break;
        case WM_HSCROLL:
            if ((HWND)lp == volume && playback) playback->volume = (float)SendMessageW(volume, TBM_GETPOS, 0, 0) / 100.0f;
            return 0;
        case WM_NOTIFY: {
            auto* n = (NMHDR*)lp;
            if (n->hwndFrom == show_list && n->code == LVN_ITEMCHANGED) {
                auto* c = (NMLISTVIEW*)lp;
                // a check box changed (its state image)
                if ((c->uChanged & LVIF_STATE) && ((c->uNewState ^ c->uOldState) & LVIS_STATEIMAGEMASK) && data && list)
                    fill_list();
            }
            if (n->hwndFrom == list) {
                if (n->code == LVN_ITEMACTIVATE) play();
                else if (n->code == LVN_ITEMCHANGED) {
                    auto* c = (NMLISTVIEW*)lp;
                    if ((c->uNewState & LVIS_SELECTED) && !(c->uOldState & LVIS_SELECTED)) show_details();
                }
            }
            return 0;
        }
        case WM_PLAY_STARTED:
            if ((int)wp == generation && now_playing) {
                bool hq = checked(ID_HQ_MIXER);
                set_status("Playing " + now_playing->name + (hq ? " (high quality)" : " (console mixer)"));
                set_status("0:00", 1);
            }
            return 0;
        case WM_PLAY_TICK:
            if ((int)wp == generation && playback) {
                int s = (int)(lp / 10);
                set_status(fmt("%d:%02d", s / 60, s % 60), 1);
            }
            return 0;
        case WM_PLAY_ENDED: {
            std::unique_ptr<std::string> error((std::string*)lp);
            if ((int)wp == generation) {
                if (!error->empty()) message("Playback stopped.\n\n" + *error, MB_ICONERROR);
                if (playback) {
                    std::thread([p = playback.release()] { delete p; }).detach();
                    set_status("Finished " + (now_playing ? now_playing->name : std::string()));
                    set_status("", 1);
                    // the next song in the list, if that is on (and the songs are not looping forever)
                    if (error->empty() && checked(ID_PLAY_NEXT) && !checked(ID_LOOP) && now_playing) {
                        auto at = std::find(rows.begin(), rows.end(), now_playing);
                        if (at != rows.end() && at + 1 != rows.end()) {
                            int row = (int)(at - rows.begin()) + 1;
                            ListView_SetItemState(list, -1, 0, LVIS_SELECTED);
                            ListView_SetItemState(list, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                            ListView_EnsureVisible(list, row, FALSE);
                            play(rows[row]);
                        }
                    }
                }
            }
            return 0;
        }
        case WM_EXPORT_DONE: {
            std::unique_ptr<ExportResult> r((ExportResult*)lp);
            exporting = false;
            std::string done = fmt("Wrote %d of %d WAV files to %s", r->written, r->total, r->folder.c_str());
            if (r->silent)
                done += fmt(" (%d empty track%s with no sound not saved)", r->silent, r->silent == 1 ? "" : "s");
            set_status(done + (r->cancelled ? " (cancelled)" : ""));
            if (!r->failed.empty()) {
                std::string listed;
                for (size_t i = 0; i < r->failed.size() && i < 20; i++)
                    listed += r->failed[i].first + ": " + r->failed[i].second + "\n";
                message(done + ".\n\nThese could not be exported:\n" + listed, MB_ICONWARNING);
            }
            return 0;
        }
        case WM_CLOSE:
            stop();
            save_config();
            DestroyWindow(h);
            return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    instance = inst;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    Json loaded = Json::load(user_file(CONFIG));
    if (loaded.is_object()) config = loaded;

    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = window_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"RetroPlayer";
    wc.hIcon = LoadIconW(inst, L"APPICON");
    RegisterClassExW(&wc);
    window = CreateWindowExW(WS_EX_CONTROLPARENT, L"RetroPlayer", APP, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             1000, 680, nullptr, nullptr, inst, nullptr);
    UINT dpi = GetDpiForWindow(window);
    NONCLIENTMETRICSW ncm = {sizeof ncm};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi);
    ui_font = CreateFontIndirectW(&ncm.lfMessageFont);
    mono_font = CreateFontW(-MulDiv(10, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY,
                            FIXED_PITCH | FF_MODERN, L"Consolas");
    SetWindowPos(window, nullptr, 0, 0, MulDiv(1000, dpi, 96), MulDiv(680, dpi, 96), SWP_NOMOVE | SWP_NOZORDER);
    build_menu();
    create_controls();
    layout();
    ShowWindow(window, show);
    UpdateWindow(window);
    set_status("No ROM loaded");

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::string start = argc > 1 ? narrow(argv[1]) : setting("open_last", true) ? config["rom"].str("") : "";
    LocalFree(argv);
    if (!start.empty() && file_exists(start)) load_rom(start);
    else choose_rom();
    SetFocus(data ? list : filter_edit);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (TranslateAcceleratorW(window, accelerators, &msg)) continue;
        // Tab between the controls, Alt+letter for the labelled ones, Enter and Escape.
        if (IsDialogMessageW(window, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
