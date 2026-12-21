#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

namespace TelemetryV2
{
	static constexpr uint32_t kSchemaVersion = 2;
	static constexpr size_t kMinP99Samples = 30;
	static constexpr size_t kMinTailObs = 10; // >= 10 tail observations for 1% (n>=901) and 0.1% (n>=9001) low
	static constexpr size_t kDefaultFrameRingCap = 18000; // ~5 min @ 60 FPS (~144 KB)
	static constexpr int kDefaultMaxHitches = 4000;
	static constexpr double kFreezeThresholdMs = 1000.0;
	static constexpr double kQpcDiscontinuityTolS = 2.0;

	// SplitMix64 mixer for zero-dependency RFC 4122 v4 UUID generation (avoids ole32/bcrypt imports)
	inline uint64_t SplitMix64(uint64_t& x)
	{
		uint64_t z = (x += 0x9E3779B97F4A7C15ULL);
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
		return z ^ (z >> 31);
	}

	inline std::string GenerateUuidV4()
	{
		FILETIME ft = {};
		GetSystemTimeAsFileTime(&ft);
		LARGE_INTEGER qpc = {};
		QueryPerformanceCounter(&qpc);
		uint64_t stackHint = (uint64_t)(uintptr_t)&ft;
		uint64_t seed = (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime)
			^ ((uint64_t)qpc.QuadPart * 0xD6E8FEB86659FD93ULL)
			^ ((uint64_t)GetCurrentProcessId() << 32)
			^ (uint64_t)GetCurrentThreadId()
			^ stackHint;
		uint64_t a = SplitMix64(seed);
		uint64_t b = SplitMix64(seed);
		// Set RFC 4122 version 4 and variant 10xx
		a = (a & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
		b = (b & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;

		char buf[40] = {};
		_snprintf(buf, sizeof(buf) - 1,
			"%08llx-%04llx-%04llx-%04llx-%012llx",
			(unsigned long long)((a >> 32) & 0xFFFFFFFFULL),
			(unsigned long long)((a >> 16) & 0xFFFFULL),
			(unsigned long long)(a & 0xFFFFULL),
			(unsigned long long)((b >> 48) & 0xFFFFULL),
			(unsigned long long)(b & 0xFFFFFFFFFFFFULL));
		return std::string(buf);
	}

	inline bool IsValidSessionIdToken(const char* s)
	{
		if (!s) return false;
		size_t len = strlen(s);
		if (len < 8 || len > 64) return false;
		for (size_t i = 0; i < len; i++)
		{
			char c = s[i];
			bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
				(c >= '0' && c <= '9') || c == '-' || c == '_';
			if (!ok) return false;
		}
		return true;
	}

	inline int64_t FileTimeToUnixMs(const FILETIME& ft)
	{
		// 100ns ticks from 1601-01-01 to 1970-01-01
		static constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
		uint64_t t100 = (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
		if (t100 >= kEpochDiff100ns)
			return (int64_t)((t100 - kEpochDiff100ns) / 10000ULL);
		return 0;
	}

	inline std::string FileTimeToUnixMsIso(const FILETIME& ft, int64_t& outUnixMs)
	{
		outUnixMs = FileTimeToUnixMs(ft);

		SYSTEMTIME st = {};
		FileTimeToSystemTime(&ft, &st);
		char iso[40] = {};
		_snprintf(iso, sizeof(iso) - 1,
			"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
			st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
		return std::string(iso);
	}

	// Extract a simple string or integer value from a flat JSON object (no external JSON dependency).
	inline bool ExtractFlatJsonString(const char* json, const char* key, char* out, size_t cap)
	{
		if (!json || !key || !out || cap == 0) return false;
		char pat[64] = {};
		_snprintf(pat, sizeof(pat) - 1, "\"%s\"", key);
		const char* p = strstr(json, pat);
		if (!p) return false;
		p += strlen(pat);
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
		if (*p != ':') return false;
		p++;
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
		if (*p != '"') return false;
		p++;
		size_t i = 0;
		while (*p && *p != '"' && i + 1 < cap) out[i++] = *p++;
		if (*p != '"') return false;
		out[i] = '\0';
		return true;
	}

	inline bool ExtractFlatJsonUint64(const char* json, const char* key, uint64_t& out)
	{
		if (!json || !key) return false;
		char pat[64] = {};
		_snprintf(pat, sizeof(pat) - 1, "\"%s\"", key);
		const char* p = strstr(json, pat);
		if (!p) return false;
		p += strlen(pat);
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
		if (*p != ':') return false;
		p++;
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
		if (*p < '0' || *p > '9') return false;
		uint64_t v = 0;
		while (*p >= '0' && *p <= '9') { v = v * 10ULL + (uint64_t)(*p - '0'); p++; }
		out = v;
		return true;
	}

	inline bool IsPidAlive(DWORD pid)
	{
		if (pid == 0) return false;
		HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
		if (!hp) return false;
		DWORD code = 0;
		BOOL ok = GetExitCodeProcess(hp, &code);
		CloseHandle(hp);
		return ok && (code == STILL_ACTIVE);
	}

	// Resolve daemon_session_id from env var SEKIRO_DAEMON_SESSION_ID or live active_daemon.json.
	// Always fails closed to "standalone" if missing, corrupt, stale (>maxAgeS), or daemon PID is dead.
	// Note: per-game-launch launch_id MUST always be freshly generated via GenerateUuidV4().
	inline std::string ResolveDaemonSessionId(
		const wchar_t* daemonJsonPath,
		int64_t nowEpochS,
		int64_t maxAgeS,
		bool& outFromLiveDaemon,
		bool(*pidAliveFn)(DWORD) = &IsPidAlive)
	{
		outFromLiveDaemon = false;
		char envBuf[80] = {};
		DWORD envN = GetEnvironmentVariableA("SEKIRO_DAEMON_SESSION_ID", envBuf, (DWORD)sizeof(envBuf));
		if (envN > 0 && envN < sizeof(envBuf) && IsValidSessionIdToken(envBuf))
		{
			outFromLiveDaemon = true;
			return std::string(envBuf);
		}
		if (daemonJsonPath && daemonJsonPath[0])
		{
			HANDLE hf = CreateFileW(daemonJsonPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (hf != INVALID_HANDLE_VALUE)
			{
				char fbuf[512] = {};
				DWORD rd = 0;
				BOOL ok = ReadFile(hf, fbuf, (DWORD)(sizeof(fbuf) - 1), &rd, nullptr);
				CloseHandle(hf);
				if (ok && rd > 0)
				{
					fbuf[rd] = '\0';
					char sid[80] = {};
					uint64_t dPid = 0;
					uint64_t startEpoch = 0;
					if (ExtractFlatJsonString(fbuf, "daemon_session_id", sid, sizeof(sid)) &&
						ExtractFlatJsonUint64(fbuf, "daemon_pid", dPid) &&
						ExtractFlatJsonUint64(fbuf, "daemon_started_epoch_s", startEpoch) &&
						IsValidSessionIdToken(sid) &&
						dPid > 0 && dPid <= 0xFFFFFFFFULL &&
						startEpoch > 0 &&
						(nowEpochS <= 0 || (int64_t)startEpoch <= nowEpochS + 60) &&
						(nowEpochS <= 0 || (nowEpochS - (int64_t)startEpoch) <= maxAgeS) &&
						pidAliveFn && pidAliveFn((DWORD)dPid))
					{
						outFromLiveDaemon = true;
						return std::string(sid);
					}
				}
			}
		}
		return std::string("standalone");
	}

	struct QpcUtcAnchor
	{
		int64_t qpcFreq = 0;
		int64_t qpcStart = 0;
		int64_t lastQpc = 0;
		int64_t utcStartUnixMs = 0;
		int64_t lastUtcUnixMs = 0;
		std::string utcStartIso;
		uint64_t discontinuityCount = 0;

		void Init(int64_t freq, int64_t qpcNow, int64_t utcNowMs, const std::string& iso)
		{
			qpcFreq = freq;
			qpcStart = qpcNow;
			lastQpc = qpcNow;
			utcStartUnixMs = utcNowMs;
			lastUtcUnixMs = utcNowMs;
			utcStartIso = iso;
			discontinuityCount = 0;
		}

		void InitNow()
		{
			LARGE_INTEGER f = {}, q = {};
			QueryPerformanceFrequency(&f);
			QueryPerformanceCounter(&q);
			FILETIME ft = {};
			GetSystemTimeAsFileTime(&ft);
			int64_t ms = 0;
			std::string iso = FileTimeToUnixMsIso(ft, ms);
			Init(f.QuadPart, q.QuadPart, ms, iso);
		}

		// Returns relative QPC seconds and flags backward jumps or >tol divergence vs wall UTC clock.
		double Observe(int64_t qpcNow, int64_t utcNowMs, bool* outDiscontinuity = nullptr)
		{
			bool discont = false;
			if (qpcNow < lastQpc)
			{
				discont = true;
			}
			else if (qpcFreq > 0 && utcNowMs >= lastUtcUnixMs)
			{
				double dQpcS = (double)(qpcNow - lastQpc) / (double)qpcFreq;
				double dWallS = (double)(utcNowMs - lastUtcUnixMs) / 1000.0;
				if (std::fabs(dQpcS - dWallS) > kQpcDiscontinuityTolS)
					discont = true;
			}
			else if (utcNowMs < lastUtcUnixMs)
			{
				// Backward wall-clock adjustment (NTP)
				discont = true;
			}
			if (discont) discontinuityCount++;
			lastQpc = qpcNow;
			lastUtcUnixMs = utcNowMs;
			if (outDiscontinuity) *outDiscontinuity = discont;
			if (qpcFreq <= 0) return 0.0;
			double rel = (double)(qpcNow - qpcStart) / (double)qpcFreq;
			return (rel < 0.0) ? 0.0 : rel;
		}

		double ObserveNow(bool* outDiscontinuity = nullptr)
		{
			LARGE_INTEGER q = {};
			QueryPerformanceCounter(&q);
			FILETIME ft = {};
			GetSystemTimeAsFileTime(&ft);
			return Observe(q.QuadPart, FileTimeToUnixMs(ft), outDiscontinuity);
		}
	};

	// Explicit saturating monotonic sequence generator (never silently wraps to 0)
	struct SequenceGenerator
	{
		uint64_t current = 0;
		uint64_t maxSeq = (std::numeric_limits<uint64_t>::max)();
		uint64_t overflowCount = 0;

		bool Next(uint64_t& outSeq)
		{
			if (current >= maxSeq)
			{
				overflowCount++;
				outSeq = maxSeq;
				return false;
			}
			current++;
			outSeq = current;
			return true;
		}
	};

	// Nearest-Rank Ceiling percentile (Hyndman & Fan Type 1): idx = clamp(ceil(p * n) - 1, 0, n - 1)
	inline double PercentileNearestRankCeil(const std::vector<double>& sortedAsc, double p)
	{
		if (sortedAsc.empty()) return 0.0;
		size_t n = sortedAsc.size();
		double rank = std::ceil(p * (double)n);
		size_t idx = (rank <= 1.0) ? 0 : (size_t)(rank - 1.0);
		if (idx >= n) idx = n - 1;
		return sortedAsc[idx];
	}

	struct WindowStats
	{
		size_t n = 0;
		double avgMs = 0.0;
		double avgFps = 0.0;
		double p99Ms = 0.0;
		bool p99Valid = false;
		double onePctLowFps = 0.0;
		bool low1Valid = false;
		size_t low1TailObs = 0;
		double point1PctLowFps = 0.0;
		bool low01Valid = false;
		size_t low01TailObs = 0;
		double maxMs = 0.0;
	};

	// Fast equivalent of ComputeWindowStats using nth_element on a reusable scratch buffer.
	// Only sorts the worst ~1% tail slice; mathematically identical to full sort.
	inline WindowStats ComputeWindowStatsFast(const std::vector<double>& src, std::vector<double>& scratch)
	{
		WindowStats st;
		if (src.empty()) return st;
		scratch.assign(src.begin(), src.end());
		st.n = scratch.size();
		double sum = 0.0;
		for (double v : scratch) sum += v;
		st.avgMs = sum / (double)st.n;
		st.avgFps = (st.avgMs > 1e-6) ? (1000.0 / st.avgMs) : 0.0;

		double p99Rank = std::ceil(0.99 * (double)st.n);
		size_t p99Idx = (p99Rank <= 1.0) ? 0 : (size_t)(p99Rank - 1.0);
		if (p99Idx >= st.n) p99Idx = st.n - 1;

		size_t tail1 = (size_t)std::ceil(0.01 * (double)st.n);
		if (tail1 < 1) tail1 = 1;
		size_t tail01 = (size_t)std::ceil(0.001 * (double)st.n);
		if (tail01 < 1) tail01 = 1;

		size_t cut = std::min(p99Idx, std::min(st.n - tail1, st.n - tail01));
		std::nth_element(scratch.begin(), scratch.begin() + (ptrdiff_t)cut, scratch.end());
		std::sort(scratch.begin() + (ptrdiff_t)cut, scratch.end());

		st.maxMs = scratch.back();
		st.p99Ms = scratch[p99Idx];
		st.p99Valid = (st.n >= kMinP99Samples);

		st.low1TailObs = tail1;
		if (tail1 >= kMinTailObs && tail1 <= st.n)
		{
			double tsum = 0.0;
			for (size_t i = st.n - tail1; i < st.n; i++) tsum += scratch[i];
			double tavg = tsum / (double)tail1;
			st.onePctLowFps = (tavg > 1e-6) ? (1000.0 / tavg) : 0.0;
			st.low1Valid = true;
		}

		st.low01TailObs = tail01;
		if (tail01 >= kMinTailObs && tail01 <= st.n)
		{
			double tsum = 0.0;
			for (size_t i = st.n - tail01; i < st.n; i++) tsum += scratch[i];
			double tavg = tsum / (double)tail01;
			st.point1PctLowFps = (tavg > 1e-6) ? (1000.0 / tavg) : 0.0;
			st.low01Valid = true;
		}
		return st;
	}

	inline WindowStats ComputeWindowStats(std::vector<double> samples)
	{
		WindowStats st;
		if (samples.empty()) return st;
		st.n = samples.size();
		double sum = 0.0;
		for (double v : samples) sum += v;
		st.avgMs = sum / (double)st.n;
		st.avgFps = (st.avgMs > 1e-6) ? (1000.0 / st.avgMs) : 0.0;

		std::sort(samples.begin(), samples.end());
		st.maxMs = samples.back();
		st.p99Ms = PercentileNearestRankCeil(samples, 0.99);
		st.p99Valid = (st.n >= kMinP99Samples);

		size_t tail1 = (size_t)std::ceil(0.01 * (double)st.n);
		if (tail1 < 1) tail1 = 1;
		st.low1TailObs = tail1;
		if (tail1 >= kMinTailObs && tail1 <= st.n)
		{
			double tsum = 0.0;
			for (size_t i = st.n - tail1; i < st.n; i++) tsum += samples[i];
			double tavg = tsum / (double)tail1;
			st.onePctLowFps = (tavg > 1e-6) ? (1000.0 / tavg) : 0.0;
			st.low1Valid = true;
		}

		size_t tail01 = (size_t)std::ceil(0.001 * (double)st.n);
		if (tail01 < 1) tail01 = 1;
		st.low01TailObs = tail01;
		if (tail01 >= kMinTailObs && tail01 <= st.n)
		{
			double tsum = 0.0;
			for (size_t i = st.n - tail01; i < st.n; i++) tsum += samples[i];
			double tavg = tsum / (double)tail01;
			st.point1PctLowFps = (tavg > 1e-6) ? (1000.0 / tavg) : 0.0;
			st.low01Valid = true;
		}
		return st;
	}

	// Thread-safe fixed-capacity ring buffer with OVERWRITE-OLDEST policy so consumer stalls
	// always retain the MOST RECENT observations (matching rolling-window semantics) while
	// explicitly counting every evicted item in mOverflowCount.
	template<typename T>
	class BoundedRing
	{
	public:
		explicit BoundedRing(size_t capacity = kDefaultFrameRingCap)
			: mCap(capacity > 0 ? capacity : 1), mBuf(mCap) {}

		// Returns true if appended without eviction; returns false (and increments overflowCount)
		// if the oldest unread observation was overwritten to preserve the most recent sample.
		bool Push(const T& item)
		{
			std::lock_guard<std::mutex> lk(mMu);
			if (mCount >= mCap)
			{
				mBuf[mHead] = item;
				mHead = (mHead + 1) % mCap;
				mTail = mHead;
				mOverflowCount++;
				return false;
			}
			mBuf[mHead] = item;
			mHead = (mHead + 1) % mCap;
			mCount++;
			return true;
		}

		size_t DrainAll(std::vector<T>& out)
		{
			std::lock_guard<std::mutex> lk(mMu);
			out.clear();
			out.reserve(mCount);
			for (size_t i = 0; i < mCount; i++)
				out.push_back(mBuf[(mTail + i) % mCap]);
			size_t drained = mCount;
			mTail = mHead;
			mCount = 0;
			return drained;
		}

		uint64_t OverflowCount() const
		{
			std::lock_guard<std::mutex> lk(mMu);
			return mOverflowCount;
		}

		size_t Size() const
		{
			std::lock_guard<std::mutex> lk(mMu);
			return mCount;
		}

		size_t Capacity() const { return mCap; }

	private:
		size_t mCap;
		std::vector<T> mBuf;
		size_t mHead = 0;
		size_t mTail = 0;
		size_t mCount = 0;
		uint64_t mOverflowCount = 0;
		mutable std::mutex mMu;
	};

	// Fixed-capacity overwrite-oldest rolling window retaining strictly the most recent N samples.
	class RollingTailWindow
	{
	public:
		explicit RollingTailWindow(size_t capacity = kDefaultFrameRingCap)
			: mCap(capacity > 0 ? capacity : 1)
		{
			mBuf.reserve(mCap);
		}

		void Reset()
		{
			mBuf.clear();
			mWriteIdx = 0;
			mEvictedCount = 0;
			mTotalPushed = 0;
		}

		void Push(double sampleMs)
		{
			mTotalPushed++;
			if (mBuf.size() < mCap)
			{
				mBuf.push_back(sampleMs);
			}
			else
			{
				mBuf[mWriteIdx] = sampleMs;
				mWriteIdx = (mWriteIdx + 1) % mCap;
				mEvictedCount++;
			}
		}

		// Returns samples ordered oldest -> newest across wraparound.
		void CopyOrdered(std::vector<double>& out) const
		{
			out.clear();
			out.reserve(mBuf.size());
			if (mBuf.size() < mCap)
			{
				out.insert(out.end(), mBuf.begin(), mBuf.end());
				return;
			}
			for (size_t i = 0; i < mCap; i++)
				out.push_back(mBuf[(mWriteIdx + i) % mCap]);
		}

		const std::vector<double>& RawUnordered() const { return mBuf; }
		size_t Size() const { return mBuf.size(); }
		size_t Capacity() const { return mCap; }
		uint64_t EvictedCount() const { return mEvictedCount; }
		uint64_t TotalPushed() const { return mTotalPushed; }

	private:
		size_t mCap;
		std::vector<double> mBuf;
		size_t mWriteIdx = 0;
		uint64_t mEvictedCount = 0;
		uint64_t mTotalPushed = 0;
	};

	struct FrameRecord
	{
		uint64_t frameSeq = 0;
		double qpcRelS = 0.0;
		double dtMs = 0.0;
		double workMs = 0.0;
		double upscaleMs = 0.0;
		double paceWaitMs = 0.0;
		double presentMs = 0.0;
		double otherOverheadMs = 0.0;
		double hotkeyIoMs = 0.0;
	};

	inline double ComputeOtherOverheadMs(double dtMs, double workMs, double upscaleMs, double paceWaitMs, double presentMs)
	{
		double rem = dtMs - (workMs + upscaleMs + paceWaitMs + presentMs);
		return (rem > 0.0) ? rem : 0.0;
	}
}
