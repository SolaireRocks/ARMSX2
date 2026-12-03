// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Types.h"

struct StereoOut32;

// Normal-speed music during fast-forward.
//
// A game running at 3x makes its music at 3x. While fast-forward is engaged, the mixer splits each output sample in two:
// the music (the voices judged to be music, mixed through both cores with their own copy of the reverb) goes into a ring
// in emulated time, and everything else stays in the main mix. The audio callback plays the ring at 1x on top of the main
// output, so the music keeps its speed and pitch and falls behind the game. When the game changes track (a silence, or a
// burst of instruments the current track never used), the player jumps to it. After fast-forward is released, the music
// rejoins the main mix at a matching point of the song, at a silence, or at the next change of track.
//
// Nothing marks a voice as music, so it is learned per sample start address (SSA): a sample played at several different
// pitches is an instrument; a fixed-pitch sample keyed on the same tick as instruments (drums) is music too; and a sample
// from an upload (bank) whose samples are mostly music is music. Streamed audio (core input/ADMA, long-lived voices)
// counts as music only in a game that has no sequenced music, so FFX's streamed voice acting stays with the picture.
namespace SPU2::FFMusic
{
	// ---- Lifecycle (IOP thread) ----
	void Open(bool psxmode, u32 sample_rate);
	void Close();
	// Game reset or savestate load: drop the music being played and what was learned about sample banks.
	void Reset(bool keep_learning);

	// ---- Control (any thread) ----
	// Fast-forward engaged or released.
	void SetEngaged(bool engaged);
	// Gain of the music overlay: the normal-speed volume, 0 when muted.
	void SetMusicGain(float gain);

	// ---- Classifier hooks (IOP thread) ----
	void OnKeyOn(u32 core, u32 voice, u32 start_addr, u16 pitch);
	// A plain (non-ADMA) DMA write of size halfwords to SPU2 RAM at addr.
	void OnUpload(u32 addr, u32 size);
	// EE thread: the IPU took a command, so an FMV is probably playing.
	void NoteFmvActivity();

	// ---- Mixer (IOP thread) ----
	// Voices of each core that are music, as a bitmask.
	extern u32 g_music_mask[2];
	// Called at the start of every mixed sample. Returns true when this sample has to be split.
	bool BeginSample();
	bool StreamsAreMusic();
	// full is the finished output sample, music the music part of it. Returns what the main mix plays.
	StereoOut32 Produce(const StereoOut32& full, const StereoOut32& music);
	// The main mix has just handed a chunk to the output stream.
	void OnChunkWritten();
	// The core's reverb, run on the music alone with its own work area.
	StereoOut32 ShadowReverb(u32 core, const StereoOut32& input);

	// ---- Audio thread ----
	// Mixes the normal-speed music into a buffer the output stream has just filled.
	// buffered_frames: frames left in the main ring after this read; pending_frames: frames the output stream has taken
	// but not yet put in its ring (the time-stretch queue).
	void MixOverlay(float* samples, u32 num_frames, u32 channels, u32 buffered_frames, u32 pending_frames);
} // namespace SPU2::FFMusic
