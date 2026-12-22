#pragma once

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "config.h"
#include "detector.h"
#include "tilt.h"

// Sound moment engine on the board's ES8311 codec (mic in + speaker out over I2S).
// A task on core 0 streams audio and carries out the requests below.
// With an SD card in, moments are saved to it and played back from it;
// otherwise they live in PSRAM and are lost on reset. The card is looked for
// at startup, and again whenever the codec wakes for a recording or playback:
// one taken out or put in since is noticed then, and the list follows.

// 96 kHz: the microphone has real output to 40 kHz (measured). Moments made
// at 48 kHz (older firmware, or a build with -DSAMPLE_RATE_HZ=48000) still
// load and play; each moment carries its own rate.
#ifndef SAMPLE_RATE_HZ
#define SAMPLE_RATE_HZ 96000
#endif
static const int SAMPLE_RATE = SAMPLE_RATE_HZ;
// The lowest useful mic gain: below it the codec's own floor (about -92 dBFS)
// swallows the signal, and nothing is loud enough to need the headroom
static const int MIN_GAIN_DB = 18;
static const uint32_t MAX_RECORDING_SECONDS = (SAMPLE_RATE >= 96000 ? 6 : 12) * 3600; // one WAV file can't pass 4 GB
static const int MAX_MOMENTS = 500;
static const int WAVEFORM_BINS = 77;

// What a moment is about, chosen from the long-press menu: the slot of a
// category (config.h), 1..CATEGORY_MAX, or TAG_NONE
static const int TAG_NONE = 0;

struct Moment {
    int number;                      // shown as "Moment N" (momentName); numbers are never reused
    time_t recordedAt;               // UTC start of the recording, 0 if the clock wasn't set
    uint16_t startMs;                // milliseconds past recordedAt
    uint8_t tag;                     // category slot, TAG_NONE for none
    char folder[12];                 // on the SD card: the day's folder in /moments ("2026-10-28", or "undated")
    char fileName[64];               // ... and the file in it: 2026-10-28T10-05-15_nature.wav
    int16_t *samples;                // mono, SAMPLE_RATE Hz; nullptr when the moment is on the SD card
    size_t length;                   // in samples
    uint32_t sampleRate;             // of this moment's samples (older files: 48000)
    uint32_t dataOffset;             // where the samples start in the moment's file on the SD card
    float gain;                      // playback boost so the loudest moment is near full scale
    uint8_t waveform[WAVEFORM_BINS]; // loudness overview for the list, 0-255
    uint8_t micGainDb;               // the codec's gain when the recording ended (for the file's bext description)
    uint8_t micGainAuto;             // ... and whether that was auto gain
    uint8_t normalized;              // its sound has been normalized: asked again, nothing is done to it
    uint8_t ultrasonic;              // recorded in the ultrasound mode: what was heard there, not the microphone's own sound
    uint8_t timelapse;               // the recordings of a timelapse, merged ("Timelapse N")
    uint8_t anonymous;               // recorded in anonymous mode: a plain WAV file that says nothing (storage.h). No time,
                                     // tag or kind is kept; `number` is given anew each time the card is read
    uint16_t series;                 // one recording of a timelapse still to be merged: its series (scheduleSeries), else 0
    uint16_t count;                  // the number its name carries: its place among its own kind (the moments, the ultrasonic
                                     // moments, the timelapses, or the recordings of its series), so that each kind counts on
                                     // its own without gaps. 0: named by `number` (files of older firmware)
};

enum AudioState {
    AUDIO_IDLE,
    AUDIO_RECORDING,
    AUDIO_SAVING, // a finished recording is being written to the SD card
    AUDIO_PLAYING,
    AUDIO_SELF_TEST,
    AUDIO_FORMATTING, // the SD card is being formatted
    AUDIO_USB_MIC,    // the mic streams to the computer over USB (usbmic.h), until a restart
    AUDIO_DETECTOR,   // ultrasound from the mic, made audible, to the speaker (detector.h)
};

// Requires Wire to be started on the PMU/codec I2C bus (boardPowerInit does that)
bool audioInit();

// Requests, carried out by the audio task within ~16 ms.
// Play, delete and tag take a place in the list as the caller sees it now.
// The request carries that moment's number, and the audio task finds the
// moment by it, wherever the list has moved it to meanwhile. Delete and tag
// are not carried out while a recording runs: the card work would cost it sound.
// until stopped, or what fits. `series`: the recording is one of a timelapse (scheduleSeries)
void audioStartRecording(uint32_t seconds = MAX_RECORDING_SECONDS, uint16_t series = 0);
// Merges the recordings of that series into one new moment, oldest first,
// with a short fade at each join and a marker there that carries the time,
// and then removes them. Only recordings made for the series are taken; the
// others on the card stay. Nothing is removed unless the merged file is whole.
void audioMergeSeries(uint16_t series);
bool audioMerging(); // asked for and not done yet
void audioStopRecording();
void audioCancelRecording(); // stops and discards it
void audioPlay(int index);
void audioStopPlayback();
void audioDelete(int index);
// Deletes the moment with this number, wherever it sits in the list by the
// time the request is carried out (the list shifts when a recording is saved)
void audioDeleteNumber(int number);
// Has the audio task look at the card slot: a card put in since is mounted
// and its moments listed, one taken out leaves the list. Nothing while
// something records or plays; those look for themselves when they start.
void audioRecheckCard();
void audioSetTag(int index, int tag); // a category slot, or TAG_NONE
// Normalizing: the moment's sound is scaled so that its loudest sample sits
// at -0.5 dBFS, in its file on the card (storage.h) or in memory. It is done
// while nothing records or plays, a piece at a time; a recording or a
// playback asked for meanwhile comes first and the work goes on after it.
// Going to sleep puts it off until the next request of any kind.
static const int NORMALIZE_PEAK = 30935; // -0.5 dBFS
// The most a recording is raised by. A quiet room recorded at a low gain
// peaks 60 dB and more under full scale; raised all the way it is the
// codec's hiss at full level. Such a recording ends below the target.
static const float NORMALIZE_MAX_BOOST = 31.623f; // 30 dB
void audioNormalize(int index);
// With this on, every new recording is normalized once it is saved. Kept in settings, off unless turned on.
void audioSetAutoNormalize(bool on);
bool audioAutoNormalize();
// The number of the moment being normalized, 0 for none, and how far it is, 0..1
int audioNormalizing(float *progress = nullptr);
bool audioNormalizeWaiting(int number); // that moment is being normalized or waits for it
void audioClearTagsAbove(int count); // moments tagged with a slot above `count` lose the tag
// Tape-style varispeed while playing: +1 speeds up for as long as it's held,
// -1 slows down, 0 lets go: the speed drifts back to normal, or stays, by the
// setting; a tap then brings it back
void audioSpeedHold(int direction);
void audioSpeedTap();
// The Settings button held while a moment plays: the speed follows the
// device's tilt from how it is held at that moment (tilt.h). Let go, and the
// speed stays or eases back, as after the rocker.
void audioSpeedTilt(bool on);
// Which turn does what, how far and which way round (tilt.h); kept in settings
TiltSettings audioTiltSettings();
void audioSetTiltSettings(const TiltSettings &settings);
bool audioTiltEnabled(); // there is a motion sensor, and at least one turn is given something to do
bool audioTiltUsed(); // since the last audioSpeedTilt(true), the tilt left its middle: more than a click of the button
// Erases the SD card (FAT32) and drops its moments from the list; result in audioFormatResult()
void audioFormatCard();
int audioFormatResult(); // 0 none yet, 1 done, -1 failed
void audioSelfTest(); // speaker -> mic loopback check, results on serial
// For measuring the speaker with a measurement microphone: one second of
// silence, a sine sweep, one second of silence. The sweep is exponential (each
// octave takes the same time), at an eighth of full scale (-18 dBFS), and goes to the
// codec as it is: no moment's playback gain, nothing else in between.
// scripts/make_sweep.py writes the same sweep as a WAV file, to compare a
// recording of the speaker with. It has a row in Advanced settings; test
// builds also start it with the serial key 'w'.
static const int SWEEP_LOW_HZ = 50, SWEEP_HIGH_HZ = 47000, SWEEP_SECONDS = 10, SWEEP_PEAK = 4096;
void audioSpeakerSweep();
// How a moment sounds from the speaker (Advanced settings; kept in NVS as "spk"). All three play at
// a volume the speaker's amplifier stays clean at, and behind a limiter that keeps them from clipping:
// optimized: the speaker's uneven response is evened out, as measured in front of the screen on
//   2026-12-22, the range it starts to play in is lifted, and harmonics of the bass below that
//   stand in for it.
// plain ("No EQ"): nothing done to the sound; as loud as optimized.
// performer: nothing done to the sound, 9 dB louder, its loudest parts held back by the limiter.
// A change counts from the next playback. The ultrasound mode's sound is not touched.
enum SpeakerMode { SPEAKER_OPTIMIZED, SPEAKER_PLAIN, SPEAKER_PERFORMER, SPEAKER_MODE_COUNT };
void audioSetSpeakerMode(int mode);
int audioSpeakerMode();
// Builds with -DSPEAKER_EQ_TEST only (a clip in measurments/eqtest-clip.raw is built in): music from
// the speaker, with a correction to choose live, for trying corrections out by ear
void audioEqTest(bool on);
bool audioEqTestActive();
int audioEqTestChoice();
void audioEqTestChoose(int step);
const char *audioEqTestName();
void audioStartUsbMic(); // the mic's samples go to usbMicFeed() from now on; gain changes still apply
// Ultrasound, live (detector.h). It runs until it is stopped, or until
// anything else is asked of the audio: a recording, a playback, sleep. The
// screen that shows it starts it again afterwards (uiTick).
bool audioDetectorAvailable(); // the sound runs, and fast enough for ultrasound
void audioDetectorStart();
void audioDetectorStop();
int audioDetectorMode(); // DetectorMode
int audioDetectorKHz();
int audioDetectorSlower(); // times
void audioDetectorSetMode(int mode);
void audioDetectorStep(int direction); // +1 or -1: a kHz, or the next slowing
// Its gain, apart from the mic gain: in dB, or GAIN_AUTO; kept across restarts
void audioSetDetectorGain(int db);
int audioDetectorGain();
// Records what it plays, as an ultrasonic moment, until it is stopped or the
// listening ends. Listening goes on meanwhile, and the state stays
// AUDIO_DETECTOR (AUDIO_SAVING for a moment at the end).
void audioDetectorRecord(bool on);
bool audioDetectorRecording();
void audioDetectorSave(); // keeps the three in settings, if they changed
// The panel is being refreshed, which the microphone hears: until it is over,
// time stretching catches nothing
void audioDetectorIgnore(bool on);
// The codec powers down by itself after 2 s idle and back up on the next
// record or play request.
// For sleep: suspend finishes any recording, stops playback, powers the codec
// down and returns once that's done.
void audioSuspend();
bool audioAsleep(); // codec off, I2S stopped, no requests pending
void audioResume(); // after the sleep: a normalizing that was put off for it goes on

AudioState audioState();
// False when the audio chain did not start (codec or I2S): nothing can be
// recorded or played, and requests are dropped
bool audioReady();
// The list holds MAX_MOMENTS: no room for another, whatever the card has free
bool audioListFull();
// Something that went wrong with a recording, for the screen and the web page
// to say. It stays until the next recording starts.
enum AudioNotice {
    AUDIO_NOTICE_NONE,
    AUDIO_NOTICE_CARD_FAILED, // the card stopped taking data: the recording ended there, what was written is kept
    AUDIO_NOTICE_NOT_SAVED,   // a recording could not be kept at all
    AUDIO_NOTICE_NO_CARD,     // the card that was there is gone (until one is mounted again, or the next recording starts)
};
AudioNotice audioNotice(uint32_t &since); // and when it happened (millis)
float audioRecordingSeconds();
float audioRecordingLimitSeconds();
int audioPlayingIndex(); // -1 when not playing
float audioPlaybackSeconds();
float audioPlaybackSpeed(); // 1 = normal

// Mic gain in dB (0-54), or GAIN_AUTO; kept across restarts
static const int GAIN_AUTO = -1;
void audioSetMicGain(int db);
int audioMicGainSetting();

// Varispeed (holding up or down while a moment plays): the top speed, in
// times normal (1, 2, 3, 4 or 6), and how quickly the speed moves. With 1 the
// sound never runs faster than normal: the switch slows it, stops it and
// turns it backwards, up to normal speed in reverse.
enum VarispeedRamp { RAMP_GENTLE, RAMP_NORMAL, RAMP_QUICK, RAMP_COUNT };
static const int VARISPEED_MAX_CHOICES[] = {1, 2, 3, 4, 6};
static const int VARISPEED_MAX_CHOICE_COUNT = 5;
void audioSetVarispeed(int maxSpeed, int ramp, int hold); // kept in settings; -1 leaves that one as it is
int audioVarispeedMax();
int audioVarispeedRamp();
bool audioVarispeedHold(); // letting go keeps the speed (true) or glides back to normal
const char *varispeedRampName(int ramp); // "gentle", "normal", "quick"
int audioMicGain(); // in use now (with auto gain, where it last settled)
float audioSecondsLeft(); // recording time that still fits on the SD card, or in memory
float audioLongestRecording(); // seconds one recording can last: the card's room, or memory's without a card
bool audioUsingSdCard();

// Moments are ordered newest first. momentListVersion() changes whenever the list does.
int momentCount();
bool momentGet(int index, Moment &out);
void momentName(const Moment &moment, char *buf, size_t len); // "Moment 12", "Ultrasonic moment 3", "Timelapse 2", "Timelapse part 5"
uint32_t momentListVersion();
