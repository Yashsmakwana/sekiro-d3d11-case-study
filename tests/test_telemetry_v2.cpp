#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <set>
#include <thread>
#include <vector>
#include "TelemetryCore.h"

using namespace TelemetryV2;

static int gPass = 0;
static int gFail = 0;
#define CHECK(cond, msg) do { if (cond) { printf("PASS: %s\n", msg); gPass++; } else { printf("FAIL: %s\n", msg); gFail++; } } while (0)

static bool FakeAliveTrue(DWORD) { return true; }
static bool FakeAliveFalse(DWORD) { return false; }

static void WriteTextFileW(const wchar_t* path, const char* content)
{
	HANDLE hf = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	assert(hf != INVALID_HANDLE_VALUE);
	DWORD w = 0;
	WriteFile(hf, content, (DWORD)strlen(content), &w, nullptr);
	CloseHandle(hf);
}

int main()
{
	// 1. UUID v4 format & uniqueness
	std::string u1 = GenerateUuidV4();
	std::string u2 = GenerateUuidV4();
	CHECK(u1.size() == 36 && u1[14] == '4' && u1 != u2, "UUIDv4 valid format and unique across calls");

	// 2. ResolveDaemonSessionId (env override, invalid token, live JSON, dead PID, expired TTL, corrupt JSON)
	wchar_t tmpDir[MAX_PATH] = {};
	GetTempPathW(MAX_PATH, tmpDir);
	wchar_t jsonPath[MAX_PATH] = {};
	_snwprintf(jsonPath, MAX_PATH - 1, L"%lsactive_daemon_test.json", tmpDir);
	DeleteFileW(jsonPath);

	bool fromLive = false;
	SetEnvironmentVariableA("SEKIRO_DAEMON_SESSION_ID", "daemon-env-uuid-0001");
	std::string sr = ResolveDaemonSessionId(jsonPath, 1700001000LL, 3600LL, fromLive, &FakeAliveFalse);
	CHECK(fromLive && sr == "daemon-env-uuid-0001", "ResolveDaemonSessionId prefers valid SEKIRO_DAEMON_SESSION_ID");

	SetEnvironmentVariableA("SEKIRO_DAEMON_SESSION_ID", "bad;inject");
	std::string srBad = ResolveDaemonSessionId(jsonPath, 1700001000LL, 3600LL, fromLive, &FakeAliveTrue);
	CHECK(!fromLive && srBad == "standalone", "ResolveDaemonSessionId rejects invalid env token and fails closed to standalone");
	SetEnvironmentVariableA("SEKIRO_DAEMON_SESSION_ID", nullptr);

	WriteTextFileW(jsonPath, "{\"daemon_session_id\":\"daemon-json-uuid-0002\",\"daemon_pid\":1234,\"daemon_started_epoch_s\":1700000000}\n");
	std::string srLive = ResolveDaemonSessionId(jsonPath, 1700001000LL, 3600LL, fromLive, &FakeAliveTrue);
	CHECK(fromLive && srLive == "daemon-json-uuid-0002", "ResolveDaemonSessionId accepts live fresh active_daemon.json");

	std::string srDead = ResolveDaemonSessionId(jsonPath, 1700001000LL, 3600LL, fromLive, &FakeAliveFalse);
	CHECK(!fromLive && srDead == "standalone", "ResolveDaemonSessionId rejects dead daemon PID -> standalone");

	std::string srExpired = ResolveDaemonSessionId(jsonPath, 1700010000LL, 3600LL, fromLive, &FakeAliveTrue);
	CHECK(!fromLive && srExpired == "standalone", "ResolveDaemonSessionId rejects expired TTL -> standalone");

	WriteTextFileW(jsonPath, "{\"daemon_session_id\":\"daemon-json-trunc");
	std::string srCorrupt = ResolveDaemonSessionId(jsonPath, 1700001000LL, 3600LL, fromLive, &FakeAliveTrue);
	CHECK(!fromLive && srCorrupt == "standalone", "ResolveDaemonSessionId rejects corrupt/torn JSON -> standalone");
	DeleteFileW(jsonPath);

	// 3. T1: Small-bucket p99 (nearest-rank ceil) & insufficient tail obs for 1% / 0.1% low
	std::vector<double> t1(13, 16.67);
	t1.push_back(1966.47);
	WindowStats s1 = ComputeWindowStats(t1);
	CHECK(std::fabs(s1.p99Ms - 1966.47) < 0.01 && !s1.p99Valid, "T1: n=14 p99_ms=1966.47 (nearest-rank ceil), p99Valid=false (<30)");
	CHECK(!s1.low1Valid && !s1.low01Valid && s1.low1TailObs == 1, "T1: n=14 marks 1% and 0.1% low invalid (<10 tail obs)");

	// 4. T2: 1% low requires >= 10 tail observations
	std::vector<double> t900(891, 16.67);
	for (int i = 0; i < 9; i++) t900.push_back(40.0);
	WindowStats s900 = ComputeWindowStats(t900);
	CHECK(!s900.low1Valid && s900.low1TailObs == 9, "1% low rejected at n=900 (9 tail obs < 10)");

	std::vector<double> t1000(990, 16.67);
	for (int i = 0; i < 10; i++) t1000.push_back(40.0);
	WindowStats s1000 = ComputeWindowStats(t1000);
	CHECK(s1000.low1Valid && s1000.low1TailObs == 10 && std::fabs(s1000.onePctLowFps - 25.0) < 0.05 && !s1000.low01Valid,
		"1% low valid at n=1000 (10 tail obs = 25.00 FPS); 0.1% low still invalid");

	// 5. 0.1% low requires >= 10 tail observations
	std::vector<double> t9000(8991, 16.67);
	for (int i = 0; i < 9; i++) t9000.push_back(100.0);
	WindowStats s9000 = ComputeWindowStats(t9000);
	CHECK(!s9000.low01Valid && s9000.low01TailObs == 9, "0.1% low rejected at n=9000 (9 tail obs < 10)");

	std::vector<double> t10000(9990, 16.67);
	for (int i = 0; i < 10; i++) t10000.push_back(100.0);
	WindowStats s10000 = ComputeWindowStats(t10000);
	CHECK(s10000.low01Valid && s10000.low01TailObs == 10 && std::fabs(s10000.point1PctLowFps - 10.0) < 0.05,
		"0.1% low valid at n=10000 (10 tail obs = 10.00 FPS)");

	// 6. Sequence saturating overflow policy
	SequenceGenerator sg;
	sg.maxSeq = (std::numeric_limits<uint64_t>::max)();
	sg.current = sg.maxSeq - 2;
	uint64_t v = 0;
	bool ok1 = sg.Next(v); CHECK(ok1 && v == sg.maxSeq - 1, "Seq near max increments cleanly (max-1)");
	bool ok2 = sg.Next(v); CHECK(ok2 && v == sg.maxSeq, "Seq reaches max cleanly");
	bool ok3 = sg.Next(v); CHECK(!ok3 && v == sg.maxSeq && sg.overflowCount == 1, "Seq saturates instead of wrapping and increments overflowCount");

	// 7. BoundedRing OVERWRITE-OLDEST semantics (consumer stall retains most recent items!)
	BoundedRing<int> smallRing(4);
	for (int i = 1; i <= 4; i++) assert(smallRing.Push(i));
	bool over1 = smallRing.Push(5);
	bool over2 = smallRing.Push(6);
	std::vector<int> out;
	size_t dr = smallRing.DrainAll(out);
	CHECK(!over1 && !over2 && smallRing.OverflowCount() == 2 && dr == 4 && out[0] == 3 && out[1] == 4 && out[2] == 5 && out[3] == 6,
		"BoundedRing overwrite-oldest counts overflow=2 and retains most recent items 3..6");

	// 8. RollingTailWindow 30-min simulation (108,000 frames @ 60 FPS = 6 full rotations of 18,000 cap)
	RollingTailWindow tail(18000);
	// First 5 rotations (90,000 frames) include severe 250ms spikes that MUST be completely evicted.
	for (int i = 0; i < 90000; i++)
		tail.Push((i % 500 == 0) ? 250.0 : 16.67);
	// Final rotation (18,000 frames): exact known distribution (17820 x 16.67, 162 x 33.33, 18 x 50.00)
	for (int i = 0; i < 17820; i++) tail.Push(16.67);
	for (int i = 0; i < 162; i++)   tail.Push(33.33);
	for (int i = 0; i < 18; i++)    tail.Push(50.00);

	std::vector<double> ordered;
	tail.CopyOrdered(ordered);
	WindowStats ts = ComputeWindowStats(tail.RawUnordered());
	double expLow1 = 1000.0 / ((162.0 * 33.33 + 18.0 * 50.00) / 180.0); // 28.5739 FPS
	double expLow01 = 1000.0 / 50.00; // 20.00 FPS
	CHECK(tail.Size() == 18000 && tail.TotalPushed() == 108000 && tail.EvictedCount() == 90000,
		"RollingTailWindow 30-min (108k frames, 6 rotations): size=18000, evicted=90000");
	CHECK(ordered.size() == 18000 && std::fabs(ordered.front() - 16.67) < 0.01 && std::fabs(ordered.back() - 50.00) < 0.01,
		"RollingTailWindow CopyOrdered retains exact oldest->newest window across wraparound");
	CHECK(ts.low1Valid && ts.low01Valid && std::fabs(ts.maxMs - 50.00) < 0.01
		&& std::fabs(ts.onePctLowFps - expLow1) < 0.05 && std::fabs(ts.point1PctLowFps - expLow01) < 0.05,
		"RollingTailWindow 1% and 0.1% lows exact after 6 rotations (zero bleed from evicted 250ms spikes)");

	// 9. QPC discontinuity & UTC correlation checks
	QpcUtcAnchor anc;
	anc.Init(10000000, 100000000, 1700000000000LL, "2026-12-18T00:00:00.000Z");
	bool d0 = false, d1 = false, d2 = false;
	double r0 = anc.Observe(110000000, 1700000001000LL, &d0);
	double r1 = anc.Observe(105000000, 1700000002000LL, &d1);
	double r2 = anc.Observe(155000000, 1700000002500LL, &d2);
	CHECK(!d0 && std::fabs(r0 - 1.0) < 1e-6 && d1 && d2 && anc.discontinuityCount == 2 && r1 >= 0.0 && r2 > 0.0,
		"QpcUtcAnchor detects backward QPC jump and >2s UTC/QPC skew");

	// 10. Concurrent 4-thread producer stress test (overwrite-oldest)
	BoundedRing<FrameRecord> concRing(1024);
	std::atomic<uint64_t> noEvict(0);
	std::atomic<uint64_t> evicted(0);
	std::vector<std::thread> threads;
	for (int t = 0; t < 4; t++)
	{
		threads.emplace_back([&, t]() {
			for (int i = 0; i < 400; i++)
			{
				FrameRecord rec;
				rec.frameSeq = (uint64_t)(t * 1000 + i + 1);
				rec.dtMs = 16.67;
				if (concRing.Push(rec)) noEvict.fetch_add(1);
				else evicted.fetch_add(1);
			}
		});
	}
	for (auto& th : threads) th.join();
	std::vector<FrameRecord> drained;
	size_t nDrained = concRing.DrainAll(drained);
	std::set<uint64_t> uniq;
	for (const auto& r : drained) uniq.insert(r.frameSeq);
	CHECK(noEvict.load() == 1024 && evicted.load() == 576 && concRing.OverflowCount() == 576 && nDrained == 1024 && uniq.size() == 1024,
		"Concurrent 4-thread producer (overwrite-oldest): 1024 retained unique, 576 evicted, overflowCount=576");

	// 11. Producer/consumer contention with deliberate consumer stalls
	BoundedRing<FrameRecord> stallRing(256);
	std::atomic<bool> prodDone(false);
	uint64_t totalDrained = 0;
	uint64_t lastSeqSeen = 0;
	bool monoOk = true;
	const uint64_t kProdTotal = 20000;

	std::thread consumer([&]() {
		std::vector<FrameRecord> batch;
		while (!prodDone.load(std::memory_order_acquire) || stallRing.Size() > 0)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
			size_t got = stallRing.DrainAll(batch);
			for (size_t i = 0; i < got; i++)
			{
				if (batch[i].frameSeq <= lastSeqSeen) monoOk = false;
				lastSeqSeen = batch[i].frameSeq;
			}
			totalDrained += got;
		}
	});
	std::thread producer([&]() {
		for (uint64_t s = 1; s <= kProdTotal; s++)
		{
			FrameRecord rec;
			rec.frameSeq = s;
			rec.dtMs = 16.67;
			stallRing.Push(rec);
			if (s % 1000 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		prodDone.store(true, std::memory_order_release);
	});
	producer.join();
	consumer.join();
	uint64_t ov = stallRing.OverflowCount();
	CHECK(monoOk && (totalDrained + ov == kProdTotal) && lastSeqSeen == kProdTotal && ov > 0,
		"Producer/consumer stall contention: monotonic seqs, drained+overflow==20000, latest seq 20000 retained");

	// 12. Frame-time residual accounting
	double oth = ComputeOtherOverheadMs(16.67, 14.0, 0.02, 2.0, 0.08);
	CHECK(std::fabs(oth - 0.57) < 1e-6 && ComputeOtherOverheadMs(10.0, 11.0, 0.0, 0.0, 0.0) == 0.0,
		"ComputeOtherOverheadMs calculates non-negative residual overhead");

	// 13. ComputeWindowStatsFast matches ComputeWindowStats across edge sizes (incl. n=100, 18000)
	bool fastExact = true;
	std::vector<double> scratch;
	for (size_t sz : { size_t(1), size_t(14), size_t(100), size_t(900), size_t(1000), size_t(9000), size_t(10000), size_t(18000) })
	{
		std::vector<double> data;
		data.reserve(sz);
		uint64_t rng = 0x123456789ABCDEF0ULL ^ sz;
		for (size_t i = 0; i < sz; i++)
			data.push_back(12.0 + (double)(SplitMix64(rng) % 10000) / 100.0);
		WindowStats ref = ComputeWindowStats(data);
		WindowStats fst = ComputeWindowStatsFast(data, scratch);
		if (ref.n != fst.n || ref.p99Valid != fst.p99Valid || ref.low1Valid != fst.low1Valid || ref.low01Valid != fst.low01Valid ||
			std::fabs(ref.maxMs - fst.maxMs) > 1e-9 || std::fabs(ref.p99Ms - fst.p99Ms) > 1e-9 ||
			std::fabs(ref.onePctLowFps - fst.onePctLowFps) > 1e-9 || std::fabs(ref.point1PctLowFps - fst.point1PctLowFps) > 1e-9)
		{
			fastExact = false;
			printf("MISMATCH sz=%zu ref(p99=%.4f,1%%=%.4f,0.1%%=%.4f,max=%.4f) fst(p99=%.4f,1%%=%.4f,0.1%%=%.4f,max=%.4f)\n",
				sz, ref.p99Ms, ref.onePctLowFps, ref.point1PctLowFps, ref.maxMs,
				fst.p99Ms, fst.onePctLowFps, fst.point1PctLowFps, fst.maxMs);
		}
	}
	CHECK(fastExact, "ComputeWindowStatsFast matches ComputeWindowStats across n=1..18000");

	// 14. FileTimeToUnixMs matches FileTimeToUnixMsIso
	FILETIME ftNow = {};
	GetSystemTimeAsFileTime(&ftNow);
	int64_t isoMs = 0;
	FileTimeToUnixMsIso(ftNow, isoMs);
	CHECK(FileTimeToUnixMs(ftNow) == isoMs, "FileTimeToUnixMs matches FileTimeToUnixMsIso without formatting");

	// 15. Speed check for 18,000-sample ComputeWindowStatsFast
	std::vector<double> perfData(18000, 16.67);
	for (size_t i = 0; i < 18000; i += 97) perfData[i] = 33.3 + (double)(i % 19);
	LARGE_INTEGER fq = {}, q0 = {}, q1 = {};
	QueryPerformanceFrequency(&fq);
	QueryPerformanceCounter(&q0);
	for (int it = 0; it < 20; it++) { volatile double m = ComputeWindowStatsFast(perfData, scratch).p99Ms; (void)m; }
	QueryPerformanceCounter(&q1);
	double fastUs = (double)(q1.QuadPart - q0.QuadPart) * 1e6 / (double)fq.QuadPart / 20.0;
	printf("INFO: ComputeWindowStatsFast(18000) mean=%.1f us\n", fastUs);
	CHECK(fastUs > 0.0 && fastUs < 500.0, "ComputeWindowStatsFast(18000) completes in <500 us");

	printf("\nCPP_TELEMETRY_SUMMARY: PASS=%d FAIL=%d\n", gPass, gFail);
	return (gFail == 0) ? 0 : 1;
}
