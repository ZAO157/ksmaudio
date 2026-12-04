#pragma once
// Loads a convolution IR for the DLAY reverb's IR mode (Claude; development path: the release build will embed a
// fixed IR instead). WAV, PCM 16 / 24 / 32-bit or float32, any rate (resampled once to the output rate with a
// Kaiser-windowed sinc), 2 channels: the L and R outputs for a unit impulse on the LEFT input, sample 0 = the dry tap
// (tools/reverbtest/make_ir.py writes this). The right input is the mirror (Convolver.hpp).
// The spectra are cached per (path, rate) and shared by every flanger instance. Not real-time: call from constructors.
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <cmath>
#include "ksmaudio/AudioEffect/detail/Convolver.hpp"

namespace ksmaudio::AudioEffect::detail
{
	// returns channels x frames, or empty on failure
	inline std::vector<std::vector<float>> ReadWavChannels(const std::string& path, double& rate)
	{
		std::ifstream f(path, std::ios::binary);
		if (!f)
		{
			return {};
		}
		std::vector<char> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		auto u16 = [&](std::size_t o) { return static_cast<std::uint32_t>(static_cast<unsigned char>(d[o]) | (static_cast<unsigned char>(d[o + 1]) << 8)); };
		auto u32 = [&](std::size_t o) { return u16(o) | (u16(o + 2) << 16); };
		if (d.size() < 12 || std::memcmp(d.data(), "RIFF", 4) != 0 || std::memcmp(d.data() + 8, "WAVE", 4) != 0)
		{
			return {};
		}
		std::uint32_t fmt = 0, chans = 0, bits = 0;
		std::size_t dataPos = 0, dataLen = 0;
		for (std::size_t o = 12; o + 8 <= d.size();)
		{
			const std::uint32_t len = u32(o + 4);
			if (std::memcmp(d.data() + o, "fmt ", 4) == 0 && o + 8 + 16 <= d.size())
			{
				fmt = u16(o + 8);
				chans = u16(o + 10);
				rate = u32(o + 12);
				bits = u16(o + 22);
				if (fmt == 0xFFFE && len >= 40 && o + 8 + 26 <= d.size())
				{
					fmt = u16(o + 8 + 24); // WAVE_FORMAT_EXTENSIBLE: subformat GUID starts with the format code
				}
			}
			else if (std::memcmp(d.data() + o, "data", 4) == 0)
			{
				dataPos = o + 8;
				dataLen = (std::min<std::size_t>)(len, d.size() - dataPos);
			}
			o += 8 + len + (len & 1);
		}
		if (!dataPos || !chans || !(fmt == 1 || fmt == 3) || (fmt == 3 && bits != 32) || (fmt == 1 && bits != 16 && bits != 24 && bits != 32))
		{
			return {};
		}
		const std::size_t bps = bits / 8, frames = dataLen / (bps * chans);
		std::vector<std::vector<float>> out(chans, std::vector<float>(frames));
		for (std::size_t i = 0; i < frames; ++i)
		{
			for (std::uint32_t c = 0; c < chans; ++c)
			{
				const std::size_t o = dataPos + (i * chans + c) * bps;
				float v;
				if (fmt == 3)
				{
					std::memcpy(&v, d.data() + o, 4);
				}
				else if (bits == 16)
				{
					v = static_cast<std::int16_t>(u16(o)) / 32768.0f;
				}
				else if (bits == 24)
				{
					const std::int32_t s = static_cast<std::int32_t>((u16(o) | (static_cast<std::uint32_t>(static_cast<unsigned char>(d[o + 2])) << 16)) << 8) >> 8;
					v = s / 8388608.0f;
				}
				else
				{
					v = static_cast<std::int32_t>(u32(o)) / 2147483648.0f;
				}
				out[c][i] = v;
			}
		}
		return out;
	}

	// band-limited resampling (Kaiser-windowed sinc, +-32 zero crossings); sample 0 (the dry tap) stays a single sample
	inline std::vector<float> ResampleIr(const std::vector<float>& x, double from, double to)
	{
		if (from == to || x.empty())
		{
			return x;
		}
		const double ratio = to / from, cutoff = (std::min)(1.0, ratio) * 0.97;
		const int half = 32;
		const double beta = 9.0;
		auto bessel0 = [](double v) { double s = 1, t = 1; for (int k = 1; k < 40; ++k) { t *= (v / (2 * k)) * (v / (2 * k)); s += t; } return s; };
		const double ib = 1.0 / bessel0(beta);
		const std::size_t n = static_cast<std::size_t>(std::ceil(x.size() * ratio));
		std::vector<float> y(n, 0.0f);
		y[0] = x[0];
		for (std::size_t i = 1; i < n; ++i)
		{
			const double t = i / ratio; // position in the input
			const long c = static_cast<long>(std::floor(t));
			double s = 0;
			for (long k = c - half + 1; k <= c + half; ++k)
			{
				if (k < 1 || k >= static_cast<long>(x.size()))
				{
					continue; // the dry tap is handled on its own
				}
				const double u = (t - k) * cutoff;
				const double sinc = u == 0 ? 1.0 : std::sin(3.14159265358979323846 * u) / (3.14159265358979323846 * u);
				const double r = (t - k) / half;
				const double w = std::abs(r) >= 1 ? 0.0 : bessel0(beta * std::sqrt(1 - r * r)) * ib;
				s += x[k] * sinc * w * cutoff;
			}
			y[i] = static_cast<float>(s);
		}
		return y;
	}

	// Cached load: nullptr if the file is missing or not usable
	inline std::shared_ptr<const ConvolverIr> LoadIrCached(const std::string& path, double rate)
	{
		static std::mutex s_mutex;
		static std::map<std::pair<std::string, long>, std::shared_ptr<const ConvolverIr>> s_cache;
		const std::lock_guard<std::mutex> lock(s_mutex);
		const auto key = std::make_pair(path, static_cast<long>(std::lround(rate)));
		if (const auto it = s_cache.find(key); it != s_cache.end())
		{
			return it->second;
		}
		double fileRate = 0;
		auto ch = ReadWavChannels(path, fileRate);
		std::shared_ptr<const ConvolverIr> result;
		if (ch.size() == 2 && !ch[0].empty() && fileRate > 0)
		{
			result = Convolver::Build(ResampleIr(ch[0], fileRate, rate), ResampleIr(ch[1], fileRate, rate));
		}
		s_cache[key] = result; // a missing file is not retried
		return result;
	}
}
