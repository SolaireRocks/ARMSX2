// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "SPU2/FFMusic.h"
#include "SPU2/defs.h"

#include "Config.h"

#include "common/Console.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <thread>
#include <unordered_map>
#include <vector>

// See FFMusic.h for what this does. Threads:
//  - the IOP thread mixes (BeginSample/Produce/ShadowReverb) and learns (OnKeyOn/OnUpload);
//  - the audio thread plays the ring (MixOverlay);
//  - a small worker thread searches the ring for a matching point of the song (Match*).
// The ring is single-producer/single-consumer: the producer publishes s_head, the consumer reads only below it.

namespace SPU2::FFMusic
{
u32 g_music_mask[2] = {};

namespace
{
	constexpr u32 RATE = 48000;

	// About 87 seconds of music at 48 kHz, 16 MB of stereo s16.
	constexpr u32 RING_FRAMES = 1u << 22;
	constexpr u64 RING_MASK = RING_FRAMES - 1;
	constexpr u32 FEAT_BLOCK = 256;
	constexpr u32 FEAT_SHIFT = 8;
	constexpr u32 FEAT_COUNT = RING_FRAMES / FEAT_BLOCK;
	constexpr u64 FEAT_MASK = FEAT_COUNT - 1;

	// The music moves between the main mix and the ring over this long, both ways, so the handoff is a crossfade.
	constexpr float SPLIT_RAMP = 2400.0f; // 50 ms
	constexpr float SFX_RAMP = 2400.0f;

	// Track changes: the music bus quieter than this for this long, then sound again.
	constexpr s32 SILENCE_LEVEL = 48; // about -57 dBFS
	constexpr u32 SILENCE_GAP = RATE * 3 / 10;

	// Classification.
	constexpr u32 COOC_WINDOW = 96; // 2 ms: key-ons this close come from the same sequencer tick
	constexpr u32 NOVELTY_WINDOW = RATE * 3 / 4;
	constexpr u32 TRACK_MEMORY = RATE * 30;
	constexpr u32 SEQ_MEMORY = RATE * 120;
	constexpr u32 LONG_VOICE = RATE * 4;
	constexpr u32 FMV_HOLD = RATE;
	constexpr u32 MAX_SSAS = 16384;
	constexpr u32 MAX_REGIONS = 4096;
	constexpr u32 PAGE_SHIFT = 8; // 256 halfwords
	constexpr u32 PAGE_COUNT = 0x100000 >> PAGE_SHIFT;

	// Consumer.
	constexpr s64 SYNC_TOLERANCE = 512;
	constexpr s64 LAG_MIN = RATE / 10;
	constexpr u32 QUIET_LEVEL = 48;
	constexpr u32 QUIET_RUN = RATE * 15 / 100;
	constexpr u32 RELEASE_TIMEOUT = RATE * 120;

	// ---------------------------------------------------------------------------------------------------------------
	// Shared state
	// ---------------------------------------------------------------------------------------------------------------

	std::unique_ptr<s16[]> s_ring_storage;
	std::unique_ptr<float[]> s_feat_storage;
	std::atomic<s16*> s_ring{nullptr};
	std::atomic<float*> s_feat{nullptr};

	std::atomic<u64> s_head{0}; // frames of the ring the consumer may read
	std::atomic<bool> s_engaged{false};
	std::atomic<float> s_music_gain{1.0f};
	std::atomic<bool> s_rejoin_request{false};
	std::atomic<u32> s_session_id{0};
	std::atomic<u64> s_session_start{0};
	std::atomic<u64> s_split_end{~0ull};
	std::atomic<u32> s_flush_epoch{0};
	std::atomic<u32> s_flush_session{0}; // the session id when the last flush happened
	std::atomic<u32> s_fmv_counter{0};

	constexpr u32 EVENT_SLOTS = 64;
	std::array<u64, EVENT_SLOTS> s_events;
	std::atomic<u32> s_event_w{0};
	std::atomic<u64> s_last_event_pos{0}; // where the track playing now began

	// Messages from the audio thread, printed by the IOP thread.
	enum class Note : u8
	{
		Start,
		TrackJump,
		Matched,
		Silence,
		Crossfade,
		Rejoin,
		Overflow,
	};
	struct NoteEntry
	{
		Note note;
		s64 value;
	};
	constexpr u32 NOTE_SLOTS = 32;
	std::array<NoteEntry, NOTE_SLOTS> s_notes;
	std::atomic<u32> s_note_w{0};
	u32 s_note_r = 0;

	// ---------------------------------------------------------------------------------------------------------------
	// Producer state (IOP thread)
	// ---------------------------------------------------------------------------------------------------------------

	bool s_allowed = false; // a 48 kHz PS2 session
	bool s_config_on = false;
	bool s_config_sfx = false;
	u32 s_tick = 0;
	u64 s_write = 0;
	bool s_split_on = false;
	bool s_in_session = false;
	float s_g = 0.0f;
	float s_sfx_gain = 1.0f;
	u32 s_silent_run = 0;
	float s_feat_e = 0.0f;
	float s_feat_d = 0.0f;
	s32 s_prev_mono = 0;
	u32 s_session_events = 0;

	struct ShadowRevb
	{
		std::unique_ptr<s16[]> mem;
		s16 down[2][128];
		s16 up[2][128];
		u32 pos;
	};
	ShadowRevb s_revb[2];

	// ---- Classifier ----
	struct SsaStats
	{
		u64 bins = 0; // semitones the sample was keyed on at
		u32 keyons = 0;
		u32 cooc = 0; // key-ons on the same tick as an instrument
		u32 region = 0;
	};
	struct Region
	{
		u32 start = 0;
		u32 end = 0;
		u32 serial = 0;
		u32 epoch = ~0u;
		bool music = false;
		std::vector<SsaStats*> ssas;
	};
	struct RecentKeyOn
	{
		u32 time;
		SsaStats* st;
		bool melodic;
		bool credited;
	};
	struct Novelty
	{
		bool open = false;
		u32 start = 0;
		u64 pos = 0;
		bool pos_valid = false;
		u32 novel = 0;
		u32 old = 0;
		bool new_region = false;
		std::vector<u32> ssas;
	};

	std::unordered_map<u32, SsaStats> s_ssa;
	std::vector<Region> s_regions(1);
	std::unordered_map<u32, u32> s_region_by_start;
	std::array<u32, PAGE_COUNT> s_page_region = {};
	u32 s_class_epoch = 0;
	u32 s_upload_serial = 0;
	u32 s_event_upload_serial = 0;
	u32 s_last_upload_region = 0;
	u32 s_last_upload_end = 0;
	u32 s_last_upload_time = 0;
	std::array<RecentKeyOn, 32> s_recent = {};
	u32 s_recent_pos = 0;
	u32 s_last_melodic_keyon = 0;
	bool s_have_melodic = false;
	SsaStats* s_voice_stats[2][24] = {};
	u32 s_voice_keyon[2][24] = {};
	u32 s_voice_prov[2] = {};
	u32 s_last_seq_music = 0;
	bool s_seen_seq_music = false;
	u32 s_fmv_seen = 0;
	u32 s_fmv_until = 0;
	bool s_fmv_recent = false;
	std::unordered_map<u32, u32> s_track; // SSA -> last key-on, the instruments of the track playing now
	Novelty s_nov;

	// ---- Match worker ----
	struct MatchRequest
	{
		u64 pos;
		u64 live;
		u64 head;
		u64 lo;
		float threshold;
		bool forced;
		u32 serial;
	};
	struct MatchResult
	{
		bool found;
		u64 q;
		float score;
		u64 req_pos;
		bool forced;
		u32 serial;
	};
	std::atomic<int> s_match_state{0}; // 0 idle, 1 requested, 2 answered
	MatchRequest s_match_req;
	MatchResult s_match_res;
	std::thread s_match_thread;
	std::atomic<bool> s_match_quit{false};

	// ---------------------------------------------------------------------------------------------------------------
	// Helpers
	// ---------------------------------------------------------------------------------------------------------------

	__fi bool Within(u32 now, u32 then, u32 window)
	{
		return static_cast<u32>(now - then) <= window;
	}

	__fi s32 Clamp16(s32 v)
	{
		return std::clamp<s32>(v, INT16_MIN, INT16_MAX);
	}

	void PostNote(Note note, s64 value)
	{
		const u32 w = s_note_w.load(std::memory_order_relaxed);
		s_notes[w % NOTE_SLOTS] = {note, value};
		s_note_w.store(w + 1, std::memory_order_release);
	}

	void PrintNotes()
	{
		const u32 w = s_note_w.load(std::memory_order_acquire);
		if (w - s_note_r > NOTE_SLOTS)
			s_note_r = w - NOTE_SLOTS;
		for (; s_note_r != w; s_note_r++)
		{
			const NoteEntry& e = s_notes[s_note_r % NOTE_SLOTS];
			const double secs = static_cast<double>(e.value) / RATE;
			switch (e.note)
			{
				case Note::Start: Console.WriteLn("(FFMusic) Normal-speed music started."); break;
				case Note::TrackJump: Console.WriteLn("(FFMusic) New track: jumped %.2fs ahead.", secs); break;
				case Note::Matched: Console.WriteLn("(FFMusic) Matched point of the song: %.2fs behind the game now.", secs); break;
				case Note::Silence: Console.WriteLn("(FFMusic) Caught up with the game in a silence (%.2fs)." , secs); break;
				case Note::Crossfade: Console.WriteLn("(FFMusic) No matching point; crossfaded to the game (%.2fs).", secs); break;
				case Note::Rejoin: Console.WriteLn("(FFMusic) Music back in step with the game."); break;
				case Note::Overflow: Console.WriteLn("(FFMusic) Music fell %.0fs behind; skipped ahead.", secs); break;
			}
		}
	}

	void PushEvent(u64 pos)
	{
		const u32 w = s_event_w.load(std::memory_order_relaxed);
		s_events[w % EVENT_SLOTS] = pos;
		s_last_event_pos.store(pos, std::memory_order_relaxed);
		s_event_w.store(w + 1, std::memory_order_release);
		s_session_events++;
	}

	bool Allocate()
	{
		if (s_ring.load(std::memory_order_relaxed))
			return true;

		// Built without exceptions on Android: allocations that fail return null instead of throwing.
		s_ring_storage.reset(new (std::nothrow) s16[RING_FRAMES * 2]());
		s_feat_storage.reset(new (std::nothrow) float[FEAT_COUNT * 2]());
		bool ok = s_ring_storage && s_feat_storage;
		for (ShadowRevb& r : s_revb)
		{
			r.mem.reset(new (std::nothrow) s16[0x100000]());
			ok = ok && r.mem;
		}
		if (!ok)
		{
			Console.Error("(FFMusic) Not enough memory for normal-speed music; it stays off.");
			s_ring_storage.reset();
			s_feat_storage.reset();
			for (ShadowRevb& r : s_revb)
				r.mem.reset();
			s_allowed = false;
			return false;
		}

		s_feat.store(s_feat_storage.get(), std::memory_order_release);
		s_ring.store(s_ring_storage.get(), std::memory_order_release);
		return true;
	}

	// ---- Classification ----

	int PitchBin(u16 pitch)
	{
		if (pitch == 0)
			return -1;
		const int semis = static_cast<int>(std::lround(12.0 * std::log2(static_cast<double>(pitch) / 4096.0)));
		return std::clamp(semis + 48, 0, 63);
	}

	bool Melodic(const SsaStats& s)
	{
		const int notes = std::popcount(s.bins);
		if (notes < 3)
			return false;
		const int span = (63 - std::countl_zero(s.bins)) - std::countr_zero(s.bins);
		return (notes >= 4 && span >= 4) || span >= 7;
	}

	bool CoocMusic(const SsaStats& s)
	{
		return s.keyons >= 4 && s.cooc * 2 >= s.keyons;
	}

	bool SfxEvidence(const SsaStats& s)
	{
		return s.keyons >= 8 && s.cooc * 7 < s.keyons && std::popcount(s.bins) <= 1;
	}

	bool RegionMusic(u32 id)
	{
		if (id == 0 || id >= s_regions.size())
			return false;

		Region& r = s_regions[id];
		if (r.epoch == s_class_epoch)
			return r.music;

		u32 played = 0, melodic = 0, musical = 0;
		for (const SsaStats* st : r.ssas)
		{
			played++;
			const bool m = Melodic(*st);
			melodic += m;
			musical += (m || CoocMusic(*st));
		}
		r.music = (melodic >= 2 && musical * 2 >= played);
		r.epoch = s_class_epoch;
		return r.music;
	}

	bool IsMusicSsa(const SsaStats& s)
	{
		if (Melodic(s) || CoocMusic(s))
			return true;
		return RegionMusic(s.region) && !SfxEvidence(s);
	}

	void DetachRegion(Region& r)
	{
		for (SsaStats* st : r.ssas)
			st->region = 0;
		r.ssas.clear();
	}

	void ClearRegions()
	{
		for (Region& r : s_regions)
			DetachRegion(r);
		s_regions.resize(1);
		s_region_by_start.clear();
		s_page_region.fill(0);
		s_last_upload_region = 0;
		s_class_epoch++;
	}

	void ClearVoices()
	{
		for (int c = 0; c < 2; c++)
		{
			std::fill(std::begin(s_voice_stats[c]), std::end(s_voice_stats[c]), nullptr);
			s_voice_prov[c] = 0;
			g_music_mask[c] = 0;
		}
		s_recent.fill({});
		s_have_melodic = false;
	}

	void ClearLearning()
	{
		ClearRegions();
		ClearVoices();
		s_ssa.clear();
		s_track.clear();
		s_nov = {};
		s_seen_seq_music = false;
		s_class_epoch++;
	}

	bool StreamsMusicNow(u32 now)
	{
		return !s_fmv_recent && !(s_seen_seq_music && Within(now, s_last_seq_music, SEQ_MEMORY));
	}

	void TrackChange(u64 pos, bool pos_valid, const char* why)
	{
		if (pos_valid && s_in_session)
		{
			PushEvent(pos);
			Console.WriteLn("(FFMusic) Track change (%s).", why);
		}
		s_event_upload_serial = s_upload_serial;
	}

	void CloseNoveltyIfDue(u32 now)
	{
		if (!s_nov.open || Within(now, s_nov.start, NOVELTY_WINDOW))
			return;

		const u32 need = s_nov.new_region ? 2 : 3;
		if (s_nov.novel >= need && s_nov.old <= 1)
		{
			TrackChange(s_nov.pos, s_nov.pos_valid, "new instruments");
			s_track.clear();
		}
		for (const u32 ssa : s_nov.ssas)
			s_track[ssa] = now;
		s_nov.open = false;
		s_nov.ssas.clear();
	}

	u32 RecentTrackSize(u32 now)
	{
		u32 n = 0;
		for (auto it = s_track.begin(); it != s_track.end();)
		{
			if (!Within(now, it->second, TRACK_MEMORY))
			{
				it = s_track.erase(it);
				continue;
			}
			n++;
			++it;
		}
		return n;
	}

	void TrackKeyOn(u32 ssa, const SsaStats& st, u32 now)
	{
		CloseNoveltyIfDue(now);

		const auto it = s_track.find(ssa);
		if (it != s_track.end() && Within(now, it->second, TRACK_MEMORY))
		{
			it->second = now;
			if (s_nov.open)
				s_nov.old++;
			return;
		}

		if (RecentTrackSize(now) < 6)
		{
			s_track[ssa] = now;
			return;
		}

		if (!s_nov.open)
		{
			s_nov.open = true;
			s_nov.start = now;
			s_nov.pos = s_write;
			s_nov.pos_valid = s_in_session;
			s_nov.novel = 0;
			s_nov.old = 0;
			s_nov.new_region = false;
			s_nov.ssas.clear();
		}
		if (std::find(s_nov.ssas.begin(), s_nov.ssas.end(), ssa) == s_nov.ssas.end())
		{
			s_nov.ssas.push_back(ssa);
			s_nov.novel++;
		}
		if (st.region != 0 && s_regions[st.region].serial > s_event_upload_serial)
			s_nov.new_region = true;
	}

	bool VoiceIsMusic(u32 c, u32 v, u32 now, bool streams)
	{
		const SsaStats* st = s_voice_stats[c][v];
		if (!st)
			return false;
		if (IsMusicSsa(*st) || (s_voice_prov[c] >> v) & 1)
			return true;
		// A voice that has played on its own for seconds, in a game without sequenced music, is a stream.
		return streams && !Within(now, s_voice_keyon[c][v], LONG_VOICE);
	}

	void ReevaluateVoices(u32 now)
	{
		const bool streams = StreamsMusicNow(now);
		for (u32 c = 0; c < 2; c++)
		{
			u32 mask = 0;
			for (u32 v = 0; v < V_Core::NumVoices; v++)
			{
				if (Cores[c].Voices[v].ADSR.Phase == V_ADSR::PHASE_STOPPED)
				{
					s_voice_prov[c] &= ~(1u << v);
					continue;
				}
				if (VoiceIsMusic(c, v, now, streams))
					mask |= 1u << v;
			}
			g_music_mask[c] = mask;
		}
	}

	// ---- Session ----

	void StartSession()
	{
		s_in_session = true;
		s_silent_run = 0;
		s_feat_e = 0.0f;
		s_feat_d = 0.0f;
		s_prev_mono = 0;
		s_session_events = 0;
		for (ShadowRevb& r : s_revb)
		{
			std::memset(r.mem.get(), 0, 0x100000 * sizeof(s16));
			std::memset(r.down, 0, sizeof(r.down));
			std::memset(r.up, 0, sizeof(r.up));
			r.pos = 0;
		}
		ReevaluateVoices(Cycles);
		s_split_end.store(~0ull, std::memory_order_relaxed);
		s_session_start.store(s_write, std::memory_order_relaxed);
		s_session_id.fetch_add(1, std::memory_order_release);
		Console.WriteLn("(FFMusic) Fast-forward: music split from the game's other sounds.");
	}

	void EndSession()
	{
		s_in_session = false;
		s_head.store(s_write, std::memory_order_release);
		s_split_end.store(s_write, std::memory_order_release);
		Console.WriteLn("(FFMusic) Music back in the game's mix (%u track changes this time).", s_session_events);
	}

	// ---------------------------------------------------------------------------------------------------------------
	// Match worker
	// ---------------------------------------------------------------------------------------------------------------

	// Looks for a later point of the ring that sounds like the moment before pos. Game music loops, so the music
	// a lagging player has reached is usually in the ring again, further on; jumping there is close to inaudible.
	MatchResult RunMatch(const MatchRequest& req)
	{
		MatchResult res = {false, 0, 0.0f, req.pos, req.forced, req.serial};
		const s16* ring = s_ring.load(std::memory_order_acquire);
		const float* feat = s_feat.load(std::memory_order_acquire);
		if (!ring || !feat || req.head < RATE)
			return res;

		constexpr u32 Q = 128; // blocks, 0.68 s
		const u64 oldest = (req.head > RING_FRAMES - RATE * 2) ? (req.head - (RING_FRAMES - RATE * 2)) : 0;
		const u64 qb_end = (req.pos >> FEAT_SHIFT);
		if (qb_end < Q + 1 || ((qb_end - Q) << FEAT_SHIFT) < oldest)
			return res;
		const u64 qb_last = qb_end - 1; // the last complete block before pos

		// Query, z-normalised per feature.
		float qz[2][Q];
		for (u32 f = 0; f < 2; f++)
		{
			double sum = 0.0, sq = 0.0;
			for (u32 i = 0; i < Q; i++)
			{
				const float x = feat[((qb_last - Q + 1 + i) & FEAT_MASK) * 2 + f];
				sum += x;
				sq += static_cast<double>(x) * x;
			}
			const double mean = sum / Q;
			const double sd = std::sqrt(std::max(0.0, sq / Q - mean * mean));
			if (f == 0 && sd < 0.2)
				return res; // flat: silence or a drone, nothing to match on
			for (u32 i = 0; i < Q; i++)
				qz[f][i] = static_cast<float>((feat[((qb_last - Q + 1 + i) & FEAT_MASK) * 2 + f] - mean) / std::max(sd, 1e-3));
		}

		// Candidate c ends a window [c-Q+1, c] and stands for q = pos + (c - qb_last) * 256, which must not pass live.
		// Only within the track playing now: a jump into another song is never seamless.
		const u64 lo = std::max({req.lo, oldest, s_last_event_pos.load(std::memory_order_relaxed)});
		const u64 c_lo = std::max<u64>({(req.pos + RATE / 10) >> FEAT_SHIFT, (lo >> FEAT_SHIFT) + Q, qb_last + 1});
		u64 c_hi = qb_last + ((req.live > req.pos) ? ((req.live - req.pos) >> FEAT_SHIFT) : 0);
		c_hi = std::min<u64>(c_hi, (req.head >> FEAT_SHIFT) - 2);
		if (c_hi < c_lo)
			return res;

		float best = -2.0f;
		u64 best_c = 0;
		std::vector<float> scores(c_hi - c_lo + 1);
		for (u64 c = c_lo; c <= c_hi; c++)
		{
			float corr[2];
			for (u32 f = 0; f < 2; f++)
			{
				double sum = 0.0, sq = 0.0, dot = 0.0;
				for (u32 i = 0; i < Q; i++)
				{
					const float x = feat[((c - Q + 1 + i) & FEAT_MASK) * 2 + f];
					sum += x;
					sq += static_cast<double>(x) * x;
					dot += static_cast<double>(qz[f][i]) * x;
				}
				const double mean = sum / Q;
				const double sd = std::sqrt(std::max(0.0, sq / Q - mean * mean));
				corr[f] = (sd < 1e-3) ? 0.0f : static_cast<float>(dot / (Q * sd));
			}
			const float score = corr[0] * 0.6f + corr[1] * 0.4f;
			scores[c - c_lo] = score;
			if (score > best)
			{
				best = score;
				best_c = c;
			}
		}

		if (best < req.threshold)
		{
			res.score = best;
			return res;
		}

		// The latest candidate nearly as good as the best: the less lag is left, the better.
		for (u64 c = c_hi; c > best_c; c--)
		{
			if (scores[c - c_lo] >= best - 0.02f)
			{
				best_c = c;
				break;
			}
		}

		// Refine to the sample against the mono signal just before the two points.
		const u64 q0 = req.pos + (best_c - qb_last) * FEAT_BLOCK;
		constexpr s32 SEARCH = 256;
		constexpr u32 WIN = 4096;
		if (req.pos < WIN + SEARCH || q0 + SEARCH >= req.head)
			return res;
		auto mono = [ring](u64 p) { return static_cast<float>(ring[(p & RING_MASK) * 2]) + ring[(p & RING_MASK) * 2 + 1]; };
		double ref_energy = 0.0;
		for (u32 i = 0; i < WIN; i++)
		{
			const float a = mono(req.pos - WIN + i);
			ref_energy += static_cast<double>(a) * a;
		}
		double best_xc = -2.0;
		s32 best_d = 0;
		for (s32 d = -SEARCH; d <= SEARCH; d++)
		{
			const u64 q = q0 + d;
			if (q > req.live)
				break;
			double dot = 0.0, energy = 0.0;
			for (u32 i = 0; i < WIN; i += 2)
			{
				const float a = mono(req.pos - WIN + i);
				const float b = mono(q - WIN + i);
				dot += static_cast<double>(a) * b;
				energy += static_cast<double>(b) * b;
			}
			const double xc = dot / std::sqrt(std::max(1.0, ref_energy * 0.5 * energy));
			if (xc > best_xc)
			{
				best_xc = xc;
				best_d = d;
			}
		}

		// The loudness pattern can repeat where the music does not; the waveforms have to line up as well.
		if (best_xc < 0.6)
		{
			res.score = static_cast<float>(best_xc);
			return res;
		}

		res.found = true;
		res.q = q0 + best_d;
		res.score = best;
		return res;
	}

	void MatchWorker()
	{
		while (!s_match_quit.load(std::memory_order_acquire))
		{
			if (s_match_state.load(std::memory_order_acquire) == 1)
			{
				s_match_res = RunMatch(s_match_req);
				s_match_state.store(2, std::memory_order_release);
				continue;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
	}

	// ---------------------------------------------------------------------------------------------------------------
	// Consumer (audio thread)
	// ---------------------------------------------------------------------------------------------------------------

	struct Consumer
	{
		bool active = false;
		bool started = false;
		u32 session_seen = 0;
		u32 flush_seen = 0;
		u32 event_r = 0;
		u64 pos = 0;
		float frac = 0.0f;

		bool fading = false;
		bool fade_linear = false;
		bool fade_from_silence = false;
		u64 old_pos = 0;
		float old_frac = 0.0f;
		u32 fade_i = 0;
		u32 fade_len = 0;

		bool rejoin_requested = false;
		bool was_engaged = false;
		bool release_search_done = false;
		u32 release_frames = 0;
		u32 quiet_run = 0;
		u32 jump_serial = 0;
		bool match_pending = false;

		std::array<u64, 16> pending;
		u32 n_pending = 0;
	};
	Consumer c;

	void StartFade(u64 target, u32 len, bool linear, bool from_silence)
	{
		c.old_pos = c.pos;
		c.old_frac = c.frac;
		c.pos = target;
		c.frac = 0.0f;
		c.fading = true;
		c.fade_linear = linear;
		c.fade_from_silence = from_silence;
		c.fade_i = 0;
		c.fade_len = std::max<u32>(len, 1);
		c.jump_serial++;
		c.quiet_run = 0;
		c.started = true;

		u32 keep = 0;
		for (u32 i = 0; i < c.n_pending; i++)
		{
			if (c.pending[i] > target)
				c.pending[keep++] = c.pending[i];
		}
		c.n_pending = keep;
	}

	void RequestMatch(u64 live, u64 head, u64 lo, float threshold, bool forced)
	{
		if (c.match_pending || s_match_state.load(std::memory_order_acquire) != 0)
			return;
		s_match_req = {c.pos, live, head, lo, threshold, forced, c.jump_serial};
		c.match_pending = true;
		s_match_state.store(1, std::memory_order_release);
	}

	void DrainEvents()
	{
		const u32 w = s_event_w.load(std::memory_order_acquire);
		if (w - c.event_r > EVENT_SLOTS)
			c.event_r = w - EVENT_SLOTS;
		for (; c.event_r != w; c.event_r++)
		{
			const u64 p = s_events[c.event_r % EVENT_SLOTS];
			if (!c.active || p <= c.pos)
				continue;
			if (c.n_pending == c.pending.size())
			{
				std::move(c.pending.begin() + 1, c.pending.end(), c.pending.begin());
				c.n_pending--;
			}
			c.pending[c.n_pending++] = p;
		}
	}

	__fi void ReadFrame(const s16* ring, u64 pos, float frac, float& l, float& r)
	{
		const u64 a = (pos & RING_MASK) * 2;
		const u64 b = ((pos + 1) & RING_MASK) * 2;
		l = ring[a] + (ring[b] - ring[a]) * frac;
		r = ring[a + 1] + (ring[b + 1] - ring[a + 1]) * frac;
	}
} // namespace

// ---------------------------------------------------------------------------------------------------------------------
// Lifecycle and control
// ---------------------------------------------------------------------------------------------------------------------

void Open(bool psxmode, u32 sample_rate)
{
	s_allowed = !psxmode && sample_rate == RATE;
	s_config_on = s_allowed && EmuConfig.SPU2.FastForwardMusic;
	s_config_sfx = EmuConfig.SPU2.FastForwardMusicSfx;
	if (s_config_on)
		Allocate();

	if (s_allowed && !s_match_thread.joinable())
	{
		s_match_quit.store(false, std::memory_order_release);
		s_match_thread = std::thread(MatchWorker);
	}
}

void Close()
{
	Reset(false);
	if (s_match_thread.joinable())
	{
		s_match_quit.store(true, std::memory_order_release);
		s_match_thread.join();
	}
	s_match_state.store(0, std::memory_order_release);
	// The output stream is gone, so nothing reads the ring any more.
	s_ring.store(nullptr, std::memory_order_release);
	s_feat.store(nullptr, std::memory_order_release);
	s_ring_storage.reset();
	s_feat_storage.reset();
	for (ShadowRevb& r : s_revb)
		r.mem.reset();
}

void Reset(bool keep_learning)
{
	if (s_in_session)
	{
		s_in_session = false;
		s_head.store(s_write, std::memory_order_release);
		s_split_end.store(s_write, std::memory_order_release);
	}
	s_split_on = false;
	s_g = 0.0f;
	s_sfx_gain = 1.0f;
	s_rejoin_request.store(false, std::memory_order_relaxed);
	s_flush_session.store(s_session_id.load(std::memory_order_relaxed), std::memory_order_relaxed);
	s_flush_epoch.fetch_add(1, std::memory_order_release);

	if (keep_learning)
	{
		// A loaded state has its own sample banks and voices.
		ClearRegions();
		ClearVoices();
		s_track.clear();
		s_nov = {};
	}
	else
	{
		ClearLearning();
	}
}

void SetEngaged(bool engaged)
{
	s_engaged.store(engaged, std::memory_order_release);
}

void SetMusicGain(float gain)
{
	s_music_gain.store(gain, std::memory_order_relaxed);
}

void NoteFmvActivity()
{
	s_fmv_counter.fetch_add(1, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------------------------------------------------
// Classifier hooks
// ---------------------------------------------------------------------------------------------------------------------

void OnUpload(u32 addr, u32 size)
{
	if (!s_config_on)
		return;

	addr &= 0xfffff;
	const u32 end = std::min<u32>(addr + size, 0x100000);
	if (end <= addr)
		return;

	const u32 now = Cycles;
	u32 id;
	if (s_last_upload_region != 0 && addr == s_last_upload_end && Within(now, s_last_upload_time, RATE / 4) &&
		s_last_upload_region < s_regions.size())
	{
		// The next piece of the same bank.
		id = s_last_upload_region;
		s_regions[id].end = end;
	}
	else
	{
		const auto it = s_region_by_start.find(addr);
		if (it != s_region_by_start.end())
		{
			// Reloaded in place: a bank coming back or a stream buffer refilled. What was learned about it is stale.
			id = it->second;
			Region& r = s_regions[id];
			DetachRegion(r);
			r.end = end;
			r.serial = ++s_upload_serial;
			r.epoch = ~0u;
		}
		else
		{
			if (s_regions.size() >= MAX_REGIONS)
				ClearRegions();
			id = static_cast<u32>(s_regions.size());
			Region& r = s_regions.emplace_back();
			r.start = addr;
			r.end = end;
			r.serial = ++s_upload_serial;
			s_region_by_start[addr] = id;
		}
	}

	for (u32 page = addr >> PAGE_SHIFT; page <= ((end - 1) >> PAGE_SHIFT); page++)
		s_page_region[page] = id;

	s_last_upload_region = id;
	s_last_upload_end = end;
	s_last_upload_time = now;
	s_class_epoch++;
}

void OnKeyOn(u32 core, u32 voice, u32 start_addr, u16 pitch)
{
	if (!s_config_on || core > 1 || voice >= V_Core::NumVoices)
		return;

	if (s_ssa.size() >= MAX_SSAS)
		ClearLearning();

	const u32 now = Cycles;
	const u32 ssa = start_addr & 0xfffff;
	SsaStats& st = s_ssa[ssa];
	const bool was = Melodic(st) || CoocMusic(st);

	const u32 rid = s_page_region[ssa >> PAGE_SHIFT];
	if (st.region != rid)
	{
		if (st.region != 0 && st.region < s_regions.size())
		{
			std::vector<SsaStats*>& v = s_regions[st.region].ssas;
			v.erase(std::remove(v.begin(), v.end(), &st), v.end());
		}
		st.region = rid;
		if (rid != 0)
			s_regions[rid].ssas.push_back(&st);
		s_class_epoch++;
	}

	if (const int bin = PitchBin(pitch); bin >= 0)
		st.bins |= 1ull << bin;
	st.keyons++;

	const bool melodic = Melodic(st);
	bool credited = false;
	if (melodic)
	{
		// Fixed-pitch samples keyed on the same tick as this instrument: drums.
		for (RecentKeyOn& e : s_recent)
		{
			if (e.st && !e.melodic && !e.credited && Within(now, e.time, COOC_WINDOW))
			{
				e.st->cooc++;
				e.credited = true;
				s_class_epoch++;
			}
		}
		s_last_melodic_keyon = now;
		s_have_melodic = true;
	}
	else if (s_have_melodic && Within(now, s_last_melodic_keyon, COOC_WINDOW))
	{
		st.cooc++;
		credited = true;
	}
	s_recent[s_recent_pos++ % s_recent.size()] = {now, &st, melodic, credited};

	if ((Melodic(st) || CoocMusic(st)) != was)
		s_class_epoch++;

	const bool music = IsMusicSsa(st);
	const bool prov = !music && !SfxEvidence(st) && s_have_melodic && Within(now, s_last_melodic_keyon, COOC_WINDOW);

	s_voice_stats[core][voice] = &st;
	s_voice_keyon[core][voice] = now;
	const u32 bit = 1u << voice;
	s_voice_prov[core] = prov ? (s_voice_prov[core] | bit) : (s_voice_prov[core] & ~bit);
	g_music_mask[core] = (music || prov) ? (g_music_mask[core] | bit) : (g_music_mask[core] & ~bit);

	if (music)
	{
		s_last_seq_music = now;
		s_seen_seq_music = true;
		TrackKeyOn(ssa, st, now);
	}
}

// ---------------------------------------------------------------------------------------------------------------------
// Mixer
// ---------------------------------------------------------------------------------------------------------------------

bool BeginSample()
{
	if (!s_allowed)
		return false;

	const u32 now = Cycles;
	if ((++s_tick & 255) == 0)
	{
		if ((s_tick & 4095) == 0)
		{
			const bool on = EmuConfig.SPU2.FastForwardMusic;
			if (on != s_config_on)
			{
				if (on && !Allocate())
					return false;
				s_config_on = on;
				if (!on)
					Reset(false);
				Console.WriteLn("(FFMusic) Normal-speed music during fast-forward %s.", on ? "on" : "off");
			}
			s_config_sfx = EmuConfig.SPU2.FastForwardMusicSfx;

			const u32 fmv = s_fmv_counter.load(std::memory_order_relaxed);
			if (fmv != s_fmv_seen)
			{
				s_fmv_seen = fmv;
				s_fmv_until = now + FMV_HOLD;
				s_fmv_recent = true;
			}
			else if (s_fmv_recent && static_cast<s32>(now - s_fmv_until) > 0)
			{
				s_fmv_recent = false;
			}

			PrintNotes();
		}

		if (s_config_on)
		{
			CloseNoveltyIfDue(now);
			ReevaluateVoices(now);
		}
	}

	if (!s_config_on)
		return false;

	if (s_engaged.load(std::memory_order_relaxed))
	{
		s_split_on = true;
		s_rejoin_request.store(false, std::memory_order_relaxed);
	}
	else if (s_split_on && s_rejoin_request.load(std::memory_order_acquire))
	{
		s_split_on = false;
		s_rejoin_request.store(false, std::memory_order_relaxed);
	}

	const bool split = s_split_on || s_g > 0.0f;
	if (split && !s_in_session)
		StartSession();
	return split;
}

bool StreamsAreMusic()
{
	return StreamsMusicNow(Cycles);
}

StereoOut32 Produce(const StereoOut32& full, const StereoOut32& music)
{
	const float target = s_split_on ? 1.0f : 0.0f;
	if (s_g < target)
		s_g = std::min(target, s_g + 1.0f / SPLIT_RAMP);
	else if (s_g > target)
		s_g = std::max(target, s_g - 1.0f / SPLIT_RAMP);

	const float sfx_target = (s_engaged.load(std::memory_order_relaxed) && !s_config_sfx) ? 0.0f : 1.0f;
	if (s_sfx_gain < sfx_target)
		s_sfx_gain = std::min(sfx_target, s_sfx_gain + 1.0f / SFX_RAMP);
	else if (s_sfx_gain > sfx_target)
		s_sfx_gain = std::max(sfx_target, s_sfx_gain - 1.0f / SFX_RAMP);

	const s32 ml = Clamp16(music.Left);
	const s32 mr = Clamp16(music.Right);

	// Track changes: sound on the music bus again after a silence.
	if (std::max(std::abs(ml), std::abs(mr)) < SILENCE_LEVEL)
	{
		if (s_silent_run < 0x7fffffff)
			s_silent_run++;
	}
	else
	{
		if (s_silent_run >= SILENCE_GAP)
		{
			s_track.clear();
			s_nov.open = false;
			TrackChange(s_write, true, "after a silence");
		}
		s_silent_run = 0;
	}

	const s16 rl = static_cast<s16>(std::lround(ml * s_g));
	const s16 rr = static_cast<s16>(std::lround(mr * s_g));
	s16* const ring = s_ring_storage.get();
	ring[(s_write & RING_MASK) * 2] = rl;
	ring[(s_write & RING_MASK) * 2 + 1] = rr;

	// Loudness and brightness per block, for finding matching points of a song.
	const s32 mono = rl + rr;
	const float fm = static_cast<float>(mono);
	const float fd = static_cast<float>(mono - s_prev_mono);
	s_prev_mono = mono;
	s_feat_e += fm * fm;
	s_feat_d += fd * fd;
	if (((s_write + 1) & (FEAT_BLOCK - 1)) == 0)
	{
		float* const feat = s_feat_storage.get();
		const u64 blk = (s_write >> FEAT_SHIFT) & FEAT_MASK;
		feat[blk * 2] = std::log2(1.0f + s_feat_e / FEAT_BLOCK);
		feat[blk * 2 + 1] = std::log2(1.0f + s_feat_d / FEAT_BLOCK);
		s_feat_e = 0.0f;
		s_feat_d = 0.0f;
	}

	s_write++;

	const StereoOut32 out(
		static_cast<s32>((full.Left - s_g * music.Left) * s_sfx_gain),
		static_cast<s32>((full.Right - s_g * music.Right) * s_sfx_gain));

	if (s_g == 0.0f && !s_split_on)
		EndSession();

	return out;
}

void OnChunkWritten()
{
	if (s_in_session)
		s_head.store(s_write, std::memory_order_release);
}

StereoOut32 ShadowReverb(u32 core, const StereoOut32& input)
{
	// V_Core::DoReverb on the music alone, with the shadow work area: the same arithmetic, no IRQs, and the reference
	// (scalar) resamplers.
	static constexpr u32 NUM_TAPS = 39;
	static constexpr s16 down_coefs[NUM_TAPS] = {-1, 0, 2, 0, -10, 0, 35, 0, -103, 0, 266, 0, -616, 0, 1332, 0, -2960,
		0, 10246, 16384, 10246, 0, -2960, 0, 1332, 0, -616, 0, 266, 0, -103, 0, 35, 0, -10, 0, 2, 0, -1};

	const V_Core& thiscore = Cores[core];
	ShadowRevb& sr = s_revb[core];
	if (thiscore.EffectsStartA >= thiscore.EffectsEndA)
		return StereoOut32::Empty;

	const StereoOut32 in_sample = clamp_mix(input);
	sr.down[0][sr.pos] = static_cast<s16>(in_sample.Left);
	sr.down[1][sr.pos] = static_cast<s16>(in_sample.Right);
	sr.down[0][sr.pos | 64] = static_cast<s16>(in_sample.Left);
	sr.down[1][sr.pos | 64] = static_cast<s16>(in_sample.Right);

	const bool R = Cycles & 1;
	const u32 start = thiscore.EffectsStartA & 0x3f'ffff;
	const u32 end = (thiscore.EffectsEndA & 0x3f'ffff) | 0xffff;
	auto index = [start, end](s32 offset) {
		u32 x = ((Cycles >> 1) + offset) % ((end - start) + 1);
		x += start;
		return x & 0xf'ffff;
	};

	const V_Reverb& rv = thiscore.Revb;
	const u32 same_src = index(R ? rv.SAME_R_SRC : rv.SAME_L_SRC);
	const u32 same_dst = index(R ? rv.SAME_R_DST : rv.SAME_L_DST);
	const u32 same_prv = index(R ? rv.SAME_R_DST - 1 : rv.SAME_L_DST - 1);
	const u32 diff_src = index(R ? rv.DIFF_L_SRC : rv.DIFF_R_SRC);
	const u32 diff_dst = index(R ? rv.DIFF_R_DST : rv.DIFF_L_DST);
	const u32 diff_prv = index(R ? rv.DIFF_R_DST - 1 : rv.DIFF_L_DST - 1);
	const u32 comb1_src = index(R ? rv.COMB1_R_SRC : rv.COMB1_L_SRC);
	const u32 comb2_src = index(R ? rv.COMB2_R_SRC : rv.COMB2_L_SRC);
	const u32 comb3_src = index(R ? rv.COMB3_R_SRC : rv.COMB3_L_SRC);
	const u32 comb4_src = index(R ? rv.COMB4_R_SRC : rv.COMB4_L_SRC);
	const u32 apf1_src = index(R ? (rv.APF1_R_DST - rv.APF1_SIZE) : (rv.APF1_L_DST - rv.APF1_SIZE));
	const u32 apf1_dst = index(R ? rv.APF1_R_DST : rv.APF1_L_DST);
	const u32 apf2_src = index(R ? (rv.APF2_R_DST - rv.APF2_SIZE) : (rv.APF2_L_DST - rv.APF2_SIZE));
	const u32 apf2_dst = index(R ? rv.APF2_R_DST : rv.APF2_L_DST);

	s16* const m = sr.mem.get();

	s32 down = 0;
	{
		const u32 idx = (sr.pos - NUM_TAPS) & 63;
		for (u32 i = 0; i < NUM_TAPS; i++)
			down += sr.down[R][idx + i] * down_coefs[i];
		down = clamp_mix(down >> 15);
	}

#define MUL(x, y) ((x) * (y) >> 15)
	const s32 in = MUL(R ? rv.IN_COEF_R : rv.IN_COEF_L, down);
	const s32 same = MUL(rv.IIR_VOL, in + MUL(rv.WALL_VOL, m[same_src]) - m[same_prv]) + m[same_prv];
	const s32 diff = MUL(rv.IIR_VOL, in + MUL(rv.WALL_VOL, m[diff_src]) - m[diff_prv]) + m[diff_prv];
	s32 out = MUL(rv.COMB1_VOL, m[comb1_src]) + MUL(rv.COMB2_VOL, m[comb2_src]) + MUL(rv.COMB3_VOL, m[comb3_src]) +
			  MUL(rv.COMB4_VOL, m[comb4_src]);
	const s32 apf1 = out - MUL(rv.APF1_VOL, m[apf1_src]);
	out = m[apf1_src] + MUL(rv.APF1_VOL, apf1);
	const s32 apf2 = out - MUL(rv.APF2_VOL, m[apf2_src]);
	out = m[apf2_src] + MUL(rv.APF2_VOL, apf2);
#undef MUL

	if (thiscore.FxEnable)
	{
		m[same_dst] = static_cast<s16>(clamp_mix(same));
		m[diff_dst] = static_cast<s16>(clamp_mix(diff));
		m[apf1_dst] = static_cast<s16>(clamp_mix(apf1));
		m[apf2_dst] = static_cast<s16>(clamp_mix(apf2));
	}

	out = clamp_mix(out);
	sr.up[R][sr.pos] = static_cast<s16>(out);
	sr.up[!R][sr.pos] = 0;
	sr.up[R][sr.pos | 64] = static_cast<s16>(out);
	sr.up[!R][sr.pos | 64] = 0;
	sr.pos = (sr.pos + 1) & 63;

	s32 l = 0, r = 0;
	const u32 idx = (sr.pos - NUM_TAPS) & 63;
	for (u32 i = 0; i < NUM_TAPS; i++)
	{
		const s32 coef = std::clamp<s32>(down_coefs[i] * 2, INT16_MIN, INT16_MAX);
		l += sr.up[0][idx + i] * coef;
		r += sr.up[1][idx + i] * coef;
	}
	return StereoOut32(clamp_mix(l >> 15), clamp_mix(r >> 15));
}

// ---------------------------------------------------------------------------------------------------------------------
// Audio thread
// ---------------------------------------------------------------------------------------------------------------------

void MixOverlay(float* samples, u32 num_frames, u32 channels, u32 buffered_frames, u32 pending_frames)
{
	const s16* const ring = s_ring.load(std::memory_order_acquire);
	if (!ring || channels == 0)
		return;

	const u32 flush = s_flush_epoch.load(std::memory_order_acquire);
	if (flush != c.flush_seen)
	{
		const u32 flush_seen = flush;
		const u32 event_r = s_event_w.load(std::memory_order_acquire);
		c = Consumer();
		c.flush_seen = flush_seen;
		c.event_r = event_r;
		// A session started after the flush is still to be played.
		c.session_seen = s_flush_session.load(std::memory_order_relaxed);
	}

	// An answer nobody waits for any more (a flush or a jump came first) frees the worker.
	if (!c.match_pending && s_match_state.load(std::memory_order_acquire) == 2)
		s_match_state.store(0, std::memory_order_release);

	const u32 sid = s_session_id.load(std::memory_order_acquire);
	if (!c.active)
	{
		if (sid == c.session_seen)
		{
			DrainEvents();
			return;
		}
		c.session_seen = sid;
		c.active = true;
		c.started = false;
		c.pos = s_session_start.load(std::memory_order_relaxed);
		c.frac = 0.0f;
		c.fading = false;
		c.rejoin_requested = false;
		c.was_engaged = true;
		c.release_search_done = false;
		c.n_pending = 0;
		PostNote(Note::Start, 0);
	}
	else if (sid != c.session_seen)
	{
		// Fast-forward again before the music had handed back: the new session carries on in the same ring.
		c.session_seen = sid;
		c.rejoin_requested = false;
	}

	DrainEvents();

	const u64 head = s_head.load(std::memory_order_acquire);
	// The main mix plays, at the first frame of this buffer, what the ring had at this index.
	const double live_d = static_cast<double>(head) - pending_frames - static_cast<double>(buffered_frames + num_frames);
	const u64 live = (live_d > 0.0) ? static_cast<u64>(live_d) : 0;
	const s64 lag = static_cast<s64>(live) - static_cast<s64>(c.pos);
	const bool engaged = s_engaged.load(std::memory_order_relaxed);

	// About to be overwritten: catch up now.
	if (head > c.pos && head - c.pos > RING_FRAMES - RATE * 2)
	{
		StartFade(live, RATE / 20, false, false);
		PostNote(Note::Overflow, lag);
	}

	// A track change the game has reached: jump to it.
	if (c.started)
	{
		u64 due = 0;
		u32 keep = 0;
		for (u32 i = 0; i < c.n_pending; i++)
		{
			const u64 p = c.pending[i];
			if (p <= c.pos)
				continue;
			if (p <= live && p > c.pos + LAG_MIN)
				due = std::max(due, p);
			c.pending[keep++] = p;
		}
		c.n_pending = keep;
		if (due != 0)
		{
			PostNote(Note::TrackJump, static_cast<s64>(due - c.pos));
			StartFade(due, RATE / 4, false, false);
		}
	}

	// A search for a matching point has answered.
	if (c.match_pending && s_match_state.load(std::memory_order_acquire) == 2)
	{
		const MatchResult res = s_match_res;
		s_match_state.store(0, std::memory_order_release);
		c.match_pending = false;
		if (res.serial == c.jump_serial && c.pos >= res.req_pos)
		{
			const u64 moved = c.pos - res.req_pos;
			if (res.found && res.q + moved < head)
			{
				StartFade(res.q + moved, RATE * 6 / 100, true, false);
				PostNote(Note::Matched, static_cast<s64>(live) - static_cast<s64>(c.pos));
			}
			else if (res.forced)
			{
				PostNote(Note::Crossfade, static_cast<s64>(live) - static_cast<s64>(c.pos));
				StartFade(live, RATE, false, false);
			}
		}
	}

	// Long before the ring runs out, try to skip ahead to a point that sounds the same.
	if (!c.fading && head > c.pos && head - c.pos > RING_FRAMES - RATE * 10)
		RequestMatch(live, head, head - RING_FRAMES / 2, 0.85f, true);

	if (!engaged)
	{
		if (c.was_engaged)
		{
			c.release_frames = 0;
			c.release_search_done = false;
		}

		if (c.started && !c.fading)
		{
			if (std::abs(lag) <= SYNC_TOLERANCE)
			{
				if (!c.rejoin_requested)
				{
					s_rejoin_request.store(true, std::memory_order_release);
					c.rejoin_requested = true;
					PostNote(Note::Rejoin, 0);
				}
			}
			else if (lag > LAG_MIN)
			{
				if (c.quiet_run >= QUIET_RUN)
				{
					PostNote(Note::Silence, lag);
					StartFade(live, RATE / 50, true, true);
				}
				else if (!c.release_search_done)
				{
					// A later pass of the same loop: a seamless jump that takes off most of the lag.
					c.release_search_done = true;
					RequestMatch(live, head, (live > RATE * 80) ? live - RATE * 80 : 0, 0.9f, false);
				}
				else if (c.release_frames > RELEASE_TIMEOUT && !c.match_pending)
				{
					// Still behind after all this time, with no silence or change of track to catch up in.
					c.release_frames = 0;
					PostNote(Note::Crossfade, lag);
					StartFade(live, RATE * 2, false, false);
				}
			}
		}
		c.release_frames += num_frames;
	}
	else
	{
		c.rejoin_requested = false;
	}
	c.was_engaged = engaged;

	const float gain = s_music_gain.load(std::memory_order_relaxed) / 32768.0f;
	for (u32 i = 0; i < num_frames; i++)
	{
		const double live_i = static_cast<double>(live) + i;
		if (!c.started)
		{
			// The main mix still holds music from before the split: start when it has played out.
			if (static_cast<double>(c.pos) > live_i + 256.0)
				continue;
			c.started = true;
		}

		// Close to the game, follow it (up to 2% off speed). After a release, a lag under a second is caught up at 2% fast
		// (a sixth of a second per eight seconds of music) rather than waiting for a silence; further behind, play at 1x.
		float rate = 1.0f;
		const double ahead = static_cast<double>(c.pos) + c.frac - live_i;
		if (ahead > -static_cast<double>(LAG_MIN) || (!engaged && ahead > -static_cast<double>(RATE)))
			rate = std::clamp(1.0f - static_cast<float>(ahead) * 2e-5f, 0.97f, 1.02f);

		if (c.pos + 1 >= head)
			continue; // nothing produced yet: an underrun

		float l, r;
		ReadFrame(ring, c.pos, c.frac, l, r);

		if (c.fading)
		{
			const float t = static_cast<float>(c.fade_i) / c.fade_len;
			float a_new, a_old;
			if (c.fade_linear)
			{
				a_new = t;
				a_old = 1.0f - t;
			}
			else
			{
				a_new = std::sin(t * 1.5707963f);
				a_old = std::cos(t * 1.5707963f);
			}
			float ol = 0.0f, orr = 0.0f;
			if (!c.fade_from_silence && c.old_pos + 1 < head && head - c.old_pos < RING_FRAMES)
				ReadFrame(ring, c.old_pos, c.old_frac, ol, orr);
			l = l * a_new + ol * a_old;
			r = r * a_new + orr * a_old;

			c.old_frac += rate;
			while (c.old_frac >= 1.0f)
			{
				c.old_pos++;
				c.old_frac -= 1.0f;
			}
			if (++c.fade_i >= c.fade_len)
				c.fading = false;
		}

		c.frac += rate;
		while (c.frac >= 1.0f)
		{
			c.pos++;
			c.frac -= 1.0f;
		}

		if (std::max(std::abs(l), std::abs(r)) < QUIET_LEVEL)
			c.quiet_run++;
		else
			c.quiet_run = 0;

		float* const out = samples + i * channels;
		if (channels >= 2)
		{
			out[0] += l * gain;
			out[1] += r * gain;
		}
		else
		{
			out[0] += (l + r) * 0.5f * gain;
		}
	}

	// The last frame is never read (reads interpolate towards the next one), so the end is one frame early.
	if (c.pos + 1 >= s_split_end.load(std::memory_order_acquire))
	{
		c.active = false;
		c.n_pending = 0;
	}
}
} // namespace SPU2::FFMusic
