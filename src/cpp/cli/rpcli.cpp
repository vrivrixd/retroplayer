// rpcli: Retro Player without a window, for tests (it never opens one).
//   rpcli list <file> [--all]
//   rpcli render <file> <song number or name> <out.wav> [--hq] [--loops N] [--seconds S] [--mono]
//   rpcli details <file> <song>
//   rpcli time <file> <song> [--hq] [--seconds S]     how fast it renders
//   --mute 1,3  --solo 2  --tempo 1.5  --fade S  --no-fade     parts, speed and the ending
//   rpcli parts <file> <song>                          the parts that can be silenced, and the tempo
//   --keys <prod.keys>                                  the Switch keys file (Switch games only)
#include <windows.h>

#include <chrono>
#include <algorithm>
#include <atomic>
#include <cmath>

#include "../core/playback.h"
#include "../core/soundset.h"
#include "../consoles/snes.h"

static Song* find(SoundSet& set, const std::string& query) {
    for (auto& s : set.songs)
        if (s->name == query) return s.get();
    bool digits = !query.empty() && query.find_first_not_of("0123456789") == std::string::npos;
    if (digits)
        for (auto& s : set.songs)
            if (s->number == atoi(query.c_str())) return s.get();
    Song* match = nullptr;
    int count = 0;
    for (auto& s : set.songs)
        if (lower(s->name).find(lower(query)) != std::string::npos) { match = s.get(); count++; }
    if (count == 1) return match;
    throw Error("no single song matches '" + query + "'");
}

static void out(const std::string& text) {
    fwrite(text.data(), 1, text.size(), stdout);
    fputc('\n', stdout);
}

int wmain(int argc, wchar_t** wargv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> args;
    for (int i = 1; i < argc; i++) args.push_back(narrow(wargv[i]));
    auto flag = [&](const std::string& name) {
        for (size_t i = 0; i < args.size(); i++)
            if (args[i] == name) { args.erase(args.begin() + i); return true; }
        return false;
    };
    auto value = [&](const std::string& name, const std::string& fallback) {
        for (size_t i = 0; i + 1 < args.size(); i++)
            if (args[i] == name) {
                std::string v = args[i + 1];
                args.erase(args.begin() + i, args.begin() + i + 2);
                return v;
            }
        return fallback;
    };
    try {
        Options options;
        options.hq = flag("--hq");
        switch_keys_path() = value("--keys", "");
        bool all = flag("--all");
        if (flag("--mono")) options.channels = "mono";
        options.loops = atoi(value("--loops", "2").c_str());
        options.max_seconds = atof(value("--seconds", "900").c_str());
        options.fade = !flag("--no-fade");
        options.fade_seconds = atof(value("--fade", "8").c_str());
        options.tempo = atof(value("--tempo", "1").c_str());
        std::string muted = value("--mute", "");
        for (size_t at = 0; at < muted.size();) {
            size_t comma = muted.find(',', at);
            if (comma == std::string::npos) comma = muted.size();
            int n = atoi(muted.substr(at, comma - at).c_str());
            if (n >= 1 && n <= 32) options.mute |= 1u << (n - 1);
            at = comma + 1;
        }
        std::string solo = value("--solo", "");
        if (!solo.empty()) options.mute = ~(1u << (atoi(solo.c_str()) - 1));
        if (args.size() < 2) {
            out("usage: rpcli list|render|details|time|play <file> ...");
            return 2;
        }
        std::string command = args[0];
        auto t0 = std::chrono::steady_clock::now();
        auto set = open_rom(args[1], [](const std::string& s) { fprintf(stderr, "%s\n", s.c_str()); });
        double opened = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (command == "list") {
            out(fmt("%s | %s | %zu entries | opened in %.2f s", set->kind.c_str(), set->title.c_str(), set->songs.size(), opened));
            for (auto& l : set->log) out(l);
            std::vector<Song*> sorted;
            for (auto& s : set->songs) sorted.push_back(s.get());
            std::stable_sort(sorted.begin(), sorted.end(), [](Song* a, Song* b) {
                bool na = a->number < 0, nb = b->number < 0;
                if (na != nb) return !na;
                if (a->number != b->number) return a->number < b->number;
                return a->name < b->name;
            });
            for (Song* s : sorted) {
                if (!all && !s->is_music) continue;
                out(fmt("%s\t%s", s->number < 0 ? "None" : std::to_string(s->number).c_str(), s->name.c_str()) + fmt("\t%s\t%d\t%s\t%s", s->address ? fmt("0x%08llX", (unsigned long long)s->address).c_str() : "-",
                        s->tracks, s->bank.c_str(), set->player_name(*s).c_str()));
            }
            return 0;
        }
        if (args.size() < 3) throw Error("which song?");
        Song* song = find(*set, args[2]);
        if (command == "details") {
            for (auto& l : set->describe(*song)) out(l);
            return 0;
        }
        if (command == "spctrace") {
            // the SNES sound chip's first 0x500 bytes after every block, for the loop watch's study
            if (args.size() < 5) throw Error("rpcli spctrace <file> <song> <seconds> <out.bin>");
            auto r = make_renderer(*set, *song, options);
            auto* sr = dynamic_cast<snes::SnesRenderer*>(r.get());
            if (!sr) throw Error("not a SNES song");
            double want = atof(args[3].c_str()), got = 0;
            std::vector<float> block;
            Bytes trace;
            while (got < want && sr->next(block)) {
                got += block.size() / 2.0 / sr->rate;
                trace.insert(trace.end(), sr->spc.ram(), sr->spc.ram() + 0x500);
            }
            write_file(args[4], trace.data(), trace.size());
            out(fmt("%d blocks", (int)(trace.size() / 0x500)));
            return 0;
        }
        if (command == "spcpc") {
            // where the SPC700 is, sampled every 8 output frames: "<seconds> <pc>" lines
            if (args.size() < 5) throw Error("rpcli spcpc <file> <song> <seconds> <out.txt>");
            auto r = make_renderer(*set, *song, options);
            auto* sr = dynamic_cast<snes::SnesRenderer*>(r.get());
            if (!sr) throw Error("not a SNES song");
            double want = atof(args[3].c_str());
            std::string text;
            for (long f = 0; f < (long)(want * 32000); f += 8) {
                sr->render(8);
                text += fmt("%.4f %04X\n", f / 32000.0, sr->spc.pc());
            }
            write_file(args[4], (const u8*)text.data(), text.size());
            return 0;
        }
        if (command == "spcstate") {
            // the SNES sound chip's memory and DSP registers after some seconds (65536 + 128 bytes)
            if (args.size() < 5) throw Error("rpcli spcstate <file> <song> <seconds> <out.bin>");
            auto r = make_renderer(*set, *song, options);
            auto* sr = dynamic_cast<snes::SnesRenderer*>(r.get());
            if (!sr) throw Error("not a SNES song");
            double want = atof(args[3].c_str()), got = 0;
            std::vector<float> block;
            bool poked = args.size() <= 5;
            while (got < want && sr->next(block)) {
                got += block.size() / 2.0 / sr->rate;
                if (!poked && got >= 0.5) {   // extra "port:value" writes, as a game would make
                    for (size_t i = 5; i < args.size(); i++) {
                        int port = 0, value = 0;
                        sscanf(args[i].c_str(), "%d:%x", &port, &value);
                        sr->spc.write_port(port, value);
                    }
                    poked = true;
                }
            }
            Bytes state(sr->spc.ram(), sr->spc.ram() + 65536);
            for (int i = 0; i < 128; i++) state.push_back((u8)sr->spc.dsp(i));
            write_file(args[4], state.data(), state.size());
            out(fmt("state after %.2f s", got));
            return 0;
        }
        if (command == "parts") {
            auto names = set->parts(*song);
            for (size_t i = 0; i < names.size(); i++) out(fmt("%zu\t", i + 1) + names[i]);
            out(set->can_tempo(*song) ? "tempo: yes" : "tempo: no");
            return 0;
        }
        if (command == "play") {
            // Plays muted through the sound card (nothing is heard), to test the live path.
            double wait = atof(value("--for", "3").c_str());
            std::string error = "-";
            std::atomic<int> ticks{0};
            Playback::Events ev;
            ev.tick = [&](double) { ticks++; };
            ev.ended = [&](const std::string& e) { error = e; };
            Options live = options;
            live.loops = 0;
            live.max_seconds = INFINITY;
            SoundSet* raw = set.get();
            Playback p([raw, song, live] { return make_renderer(*raw, *song, live); }, live.channels, ev);
            p.mute = true;
            std::vector<float> captured;
            std::string capture_to = value("--capture", "");
            if (!capture_to.empty()) p.capture = &captured;
            p.start();
            Sleep(DWORD(wait * 1000));
            double played = p.seconds();
            p.halt();
            bool done = p.wait(2000);
            if (!capture_to.empty()) write_wav(capture_to, captured, set->render(*song, live)->rate);
            out(fmt("played %.2f s muted in %.1f s; ticks %d; stopped cleanly: %s; error: %s", played, wait, ticks.load(),
                    done ? "yes" : "no", error.empty() ? "none" : error.c_str()));
            return 0;
        }
        auto r = make_renderer(*set, *song, options);
        auto t1 = std::chrono::steady_clock::now();
        std::vector<float> audio = render_all(*r, options.channels);
        double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count();
        double seconds = audio.size() / 2.0 / r->rate;
        if (command == "render") {
            if (args.size() < 4) throw Error("where to?");
            write_wav(args[3], audio, r->rate);
        }
        if (!r->note.empty()) out(r->note);
        out(fmt("%s: %.2f s at %d Hz, rendered in %.2f s (x%.0f), opened in %.2f s", song->name.c_str(), seconds, r->rate,
                took, took > 0 ? seconds / took : 0.0, opened));
        return 0;
    } catch (const std::exception& e) {
        out(std::string("error: ") + e.what());
        return 1;
    }
}
