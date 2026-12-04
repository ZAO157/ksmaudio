#pragma once
// Compile-time switches of the osu!lazer-style timing (Claude), shared by ksmaudio.cpp and Stream.cpp.
// Set them on the ksmaudio project only.
//   KSM_LAZER_TIMING      (default false) on/off; false = the official timing, everything below unused
//   KSM_LAZER_BUFFER      (ms, default 10) default of the device buffer below
//   KSM_LAZER_DEVICE_BUFFER (ms, default KSM_LAZER_BUFFER = 10) BASS's device buffer. On WASAPI shared output the Windows
//                         mixer runs in 10 ms periods, so 10 leaves no headroom (ZAO, 2026-11-28: 10 / 10 broke up)
//   KSM_LAZER_MUSIC_BUFFER (ms, default 0, ZAO 2026-11-30) the music stream's playback buffer: decoding and the effects
//                         run ahead in BASS's update thread (every 5 ms) with this much slack (0 = unbuffered: all of it
//                         inside the device thread). ZAO, 2026-11-30: device 10 / music 0 sounds clean; the earlier
//                         crackling was likely a noisy device connection
//   KSM_LAZER_SE_LEAD_MS  (ms, default the official 70 on Windows / 35 elsewhere) how early sound effects start.
//                         Music and sound effects leave through the same device (and the same master limiter), so
//                         their device latency cancels; the lead is an empirical value: calibrate it by ear
//                         (the in-game audio offset shifts it too).
#ifndef KSM_LAZER_TIMING
#define KSM_LAZER_TIMING false
#endif
#ifndef KSM_LAZER_BUFFER
#define KSM_LAZER_BUFFER 10
#endif
#ifndef KSM_LAZER_DEVICE_BUFFER
#define KSM_LAZER_DEVICE_BUFFER KSM_LAZER_BUFFER
#endif
#ifndef KSM_LAZER_MUSIC_BUFFER
#define KSM_LAZER_MUSIC_BUFFER 0
#endif
#ifndef KSM_LAZER_SE_LEAD_MS
#ifdef _WIN32
#define KSM_LAZER_SE_LEAD_MS 70
#else
#define KSM_LAZER_SE_LEAD_MS 35
#endif
#endif
