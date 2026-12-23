// Live playback: a thread makes the renderer, renders ahead and feeds the sound card (WASAPI).
// Stopping fades the last 10 ms out and goes silent at once.
#pragma once

#include <atomic>
#include <thread>

#include "soundset.h"

class Playback {
public:
    using Make = std::function<std::unique_ptr<Renderer>()>;
    struct Events {
        std::function<void(Renderer&)> started;           // the renderer is made, sound is about to start
        std::function<void(double)> tick;                 // seconds played, every half second
        std::function<void(const std::string&)> ended;    // "" or the error
    };

    Playback(Make make, std::string channels, Events events);
    ~Playback();
    void start();
    void halt();                       // fade out and stop (returns at once)
    bool wait(int ms);                 // true once the thread has finished
    std::atomic<float> volume{0.8f};
    std::atomic<bool> mute{false};
    // The parts silent and the tempo, handed to the renderer before each block (heard after the
    // few tenths of a second rendered ahead).
    std::atomic<u32> parts_muted{0};
    std::vector<float>* capture = nullptr;   // tests: what was sent to the sound card, before the volume
    std::atomic<double> tempo{1.0};
    double seconds() const { return seconds_; }

private:
    Make make_;
    std::string channels_;
    Events events_;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> finished_{false};
    std::atomic<double> seconds_{0};
    void run();
    std::string play(Renderer& r);
};
