// kzvu_flags_test: status/Q/P register writes followed by a micro-program read, on VU0 and VU1. No game data: every
// program and value is synthetic.
//
//   kzvu_flags_test            exit code 0 = all checks pass
//
// What is checked:
//   1. VU0, kzvu0SetRegs(status = s) and kzvu0Call(status = s) for all 4096 12-bit values, then a program
//      `FSAND vi1, 0xfff`: microVU seeds its status instances with the denormalized form of s and FSAND normalizes them
//      back (mVUallocSFLAGc), so vi1 must equal s. The status register written back at the end must equal s too.
//      PCSX2's vu0DenormalizeMicroStatus() (pcsx2/VU0micro.cpp), which SeedVu0Flags copied, shifts right where
//      mVUallocSFLAGd() shifts left, so only ZS/SS survived.
//   2. VU1, kzvuSetVI(kKzvuStatus, s) for all 4096 values, same program, same expectation. kzvuSetVI used to copy the
//      12-bit value into the instances unconverted.
//   3. VU1, kzvuSetVI(kKzvuQ / kKzvuP, x) after a program that ran DIV and ESQRT: `ADDq.x` / `MFP.x` must read x, and
//      the Q and P registers read back after the program must still be x.
//   4. VU0, kzvu0SetRegs(q = x): `ADDq.x vf1, vf0, Q` reads x.

#include "kzvu.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace vu
{
	enum : uint32_t { X = 8, Y = 4, Z = 2, W = 1 };
	constexpr uint32_t Ebit = 1u << 30;
	constexpr uint32_t up(uint32_t op, uint32_t dest, uint32_t ft, uint32_t fs, uint32_t fd)
	{
		return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | op;
	}
	constexpr uint32_t upS(uint32_t code, uint32_t dest, uint32_t ft, uint32_t fs)
	{
		return (dest << 21) | (ft << 16) | (fs << 11) | ((code >> 2) << 6) | (0x3C | (code & 3));
	}
	constexpr uint32_t NOPu = upS(0x2F, 0, 0, 0);
	constexpr uint32_t ADDq(uint32_t d, uint32_t fd, uint32_t fs) { return up(0x20, d, 0, fs, fd); }
	constexpr uint32_t lo(uint32_t op7) { return op7 << 25; }
	constexpr uint32_t loS(uint32_t code, uint32_t dest, uint32_t ft, uint32_t fs)
	{
		return lo(0x40) | (dest << 21) | (ft << 16) | (fs << 11) | ((code >> 2) << 6) | (0x3C | (code & 3));
	}
	constexpr uint32_t NOPl = loS(0x30, 0, 0, 0);
	// FSAND it, imm12: lower opcode 0x16; imm bit 11 in bit 21, bits 0-10 in bits 0-10.
	constexpr uint32_t FSAND(uint32_t it, uint32_t imm12) { return lo(0x16) | (((imm12 >> 11) & 1) << 21) | (it << 16) | (imm12 & 0x7FF); }
	// DIV Q, fs.fsf, ft.ftf (T3 code 0x38) and ESQRT P, fs.fsf (T3 code 0x78, VU1 only).
	constexpr uint32_t DIV(uint32_t fs, uint32_t fsf, uint32_t ft, uint32_t ftf)
	{
		return lo(0x40) | (((ftf << 2) | fsf) << 21) | (ft << 16) | (fs << 11) | ((0x38 >> 2) << 6) | (0x3C | (0x38 & 3));
	}
	constexpr uint32_t ESQRT(uint32_t fs, uint32_t fsf) { return loS(0x78, fsf, 0, fs); }
	constexpr uint32_t MFP(uint32_t d, uint32_t ft) { return loS(0x64, d, ft, 0); }
} // namespace vu

struct Pair
{
	uint32_t lower, upper;
};

static int g_checks = 0, g_failures = 0;
static void Check(bool ok, const std::string& what)
{
	g_checks++;
	if (!ok && g_failures++ < 40)
		std::printf("    FAIL: %s\n", what.c_str());
}

static uint32_t U(float f)
{
	uint32_t u;
	std::memcpy(&u, &f, 4);
	return u;
}

template <size_t N>
static void LoadVu0(const Pair (&prog)[N])
{
	std::memcpy(kzvu0CodeMem(), prog, sizeof(prog));
	kzvu0MicroWritten(0, sizeof(prog));
}

template <size_t N>
static void LoadVu1(uint32_t at, const Pair (&prog)[N])
{
	kzvuWriteMicro(at, prog, sizeof(prog));
}

using namespace vu;

static const Pair kReadStatus[] = {
	{FSAND(1, 0xFFF), NOPu | Ebit},
	{NOPl, NOPu},
};

static void TestVu0Status()
{
	std::printf("1. VU0 status write (kzvu0SetRegs / kzvu0Call) -> FSAND, 4096 values\n");
	LoadVu0(kReadStatus);
	int bad = 0, badBack = 0, badCall = 0;
	for (uint32_t s = 0; s < 0x1000; s++)
	{
		Kzvu0Regs in{};
		in.status = s;
		in.vi[1] = 0xBEEF;
		kzvu0SetRegs(in);
		kzvu0Execute(0, 1000);
		Kzvu0Regs out{};
		kzvu0GetRegs(out);
		if (out.vi[1] != s)
		{
			if (bad++ < 4)
				Check(false, "kzvu0SetRegs status=0x" + std::to_string(s) + " FSAND read " + std::to_string(out.vi[1]));
		}
		if ((out.status & 0xFFF) != s)
			badBack++;

		// Same through kzvu0Call (host COP2 file in plain memory).
		uint32_t vf[32][4] = {};
		uint16_t vi[16] = {};
		uint32_t acc[4] = {}, mac = 0, clip = 0, clip2 = 0, r[4] = {0x3F800000u, 0, 0, 0}, i = 0, q = 0x3F800000u;
		uint16_t status = static_cast<uint16_t>(s);
		vi[1] = 0xBEEF;
		Kzvu0Host h{vf, vi, acc, &status, &mac, &clip, &clip2, r, &i, &q};
		kzvu0Call(h, 0, 1000, 0);
		if (vi[1] != s)
			badCall++;
	}
	Check(bad == 0, "kzvu0SetRegs: " + std::to_string(bad) + " of 4096 status values read back wrong");
	Check(badBack == 0, "kzvu0SetRegs: " + std::to_string(badBack) + " of 4096 status registers wrong after the program");
	Check(badCall == 0, "kzvu0Call: " + std::to_string(badCall) + " of 4096 status values read back wrong");
}

static void TestVu1Status()
{
	std::printf("2. VU1 status write (kzvuSetVI) -> FSAND, 4096 values\n");
	LoadVu1(0, kReadStatus);
	int bad = 0, badBack = 0;
	for (uint32_t s = 0; s < 0x1000; s++)
	{
		kzvuSetVI(1, 0xBEEF);
		kzvuSetVI(kKzvuStatus, s);
		kzvuExecute(0, 1000);
		if (kzvuGetVI(1) != s)
		{
			if (bad++ < 4)
				Check(false, "kzvuSetVI status=0x" + std::to_string(s) + " FSAND read " + std::to_string(kzvuGetVI(1)));
		}
		if ((kzvuGetVI(kKzvuStatus) & 0xFFF) != s)
			badBack++;
	}
	Check(bad == 0, "kzvuSetVI: " + std::to_string(bad) + " of 4096 status values read back wrong");
	Check(badBack == 0, "kzvuSetVI: " + std::to_string(badBack) + " of 4096 status registers wrong after the program");
}

static void TestVu1QP()
{
	std::printf("3. VU1 Q/P write (kzvuSetVI) after a program that ran DIV/ESQRT\n");
	// vf1 = (4, 2, 9, 16): DIV Q = 4/2 = 2, ESQRT P = sqrt(16) = 4.
	const uint32_t v[4] = {U(4.0f), U(2.0f), U(9.0f), U(16.0f)};
	kzvuSetVF(1, v);
	static const Pair kInFlight[] = {
		{DIV(1, 0, 1, 1), NOPu},
		{ESQRT(1, 3), NOPu | Ebit},
		{NOPl, NOPu},
	};
	LoadVu1(0x100, kInFlight);
	kzvuExecute(0x100, 1000);
	std::printf("   after the first program: Q=%08x P=%08x\n", kzvuGetVI(kKzvuQ), kzvuGetVI(kKzvuP));

	const uint32_t xq = U(3.0f), xp = U(5.0f);
	kzvuSetVI(kKzvuQ, xq);
	kzvuSetVI(kKzvuP, xp);

	static const Pair kReadQP[] = {
		{MFP(X, 2), ADDq(X, 3, 0)},
		{NOPl, NOPu | Ebit},
		{NOPl, NOPu},
	};
	LoadVu1(0x200, kReadQP);
	kzvuExecute(0x200, 1000);
	uint32_t r2[4], r3[4];
	kzvuGetVF(2, r2);
	kzvuGetVF(3, r3);
	Check(r3[0] == xq, "ADDq.x read Q = " + std::to_string(r3[0]) + ", expected " + std::to_string(xq));
	Check(r2[0] == xp, "MFP.x read P = " + std::to_string(r2[0]) + ", expected " + std::to_string(xp));
	Check(kzvuGetVI(kKzvuQ) == xq, "Q register after the program: " + std::to_string(kzvuGetVI(kKzvuQ)));
	Check(kzvuGetVI(kKzvuP) == xp, "P register after the program: " + std::to_string(kzvuGetVI(kKzvuP)));
}

static void TestVu0Q()
{
	std::printf("4. VU0 Q write (kzvu0SetRegs) -> ADDq\n");
	static const Pair kReadQ[] = {
		{NOPl, ADDq(X, 3, 0)},
		{NOPl, NOPu | Ebit},
		{NOPl, NOPu},
	};
	LoadVu0(kReadQ);
	Kzvu0Regs in{};
	in.status = 0;
	in.q = U(7.0f);
	in.r = 0x3F800000u;
	kzvu0SetRegs(in);
	kzvu0Execute(0, 1000);
	Kzvu0Regs out{};
	kzvu0GetRegs(out);
	Check(out.vf[3][0] == U(7.0f), "VU0 ADDq.x read Q = " + std::to_string(out.vf[3][0]));
	Check(out.q == U(7.0f), "VU0 Q after the program = " + std::to_string(out.q));
}

int main()
{
	std::printf("kzvu_flags_test\n");
	KzvuConfig cfg;
	std::string err;
	if (!kzvuInit(cfg, &err))
	{
		std::printf("kzvuInit failed: %s\n", err.c_str());
		return 2;
	}
	TestVu0Status();
	TestVu1Status();
	TestVu1QP();
	TestVu0Q();
	kzvuShutdown();
	std::printf("%d checks, %d failed\n", g_checks, g_failures);
	return g_failures ? 1 : 0;
}
