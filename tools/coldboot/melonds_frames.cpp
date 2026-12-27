/* melonds_frames <rom.nds> <movie.dmv> <frames> <out dir> [step]: melonDS as a reference without a window.
 * Plays a DMOV movie (mkmovie.py) from a direct boot without a save file; writes out/fcrc.txt ("fcrc <n> <hash>",
 * the hash of a -DDSLZ_FRAMECRC build, and "snd <n> <peak>", the loudest sample) and, every step frames, out/f<n>.ppm (top screen above bottom screen).
 * build_melonds.sh builds it against melonDS' own core. */
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include "Args.h"
#include "NDS.h"
#include "NDSCart.h"
#include "Platform.h"
#include "RTC.h"
#include "SPI_Firmware.h"
using namespace melonDS;

namespace melonDS::Platform {
struct Thread { std::thread t; };
struct Semaphore { std::mutex m; std::condition_variable c; int n = 0; };
struct Mutex { std::mutex m; };
static bool s_stopped;
void SignalStop(StopReason r, void*) { fprintf(stderr, "melonDS stopped: reason %d\n", (int)r); s_stopped = true; }
std::string GetLocalFilePath(const std::string& f) { return f; }
FileHandle* OpenFile(const std::string&, FileMode) { return nullptr; }
FileHandle* OpenLocalFile(const std::string&, FileMode) { return nullptr; }
bool FileExists(const std::string&) { return false; }
bool LocalFileExists(const std::string&) { return false; }
bool CheckFileWritable(const std::string&) { return false; }
bool CheckLocalFileWritable(const std::string&) { return false; }
bool CloseFile(FileHandle*) { return true; }
bool IsEndOfFile(FileHandle*) { return true; }
bool FileReadLine(char*, int, FileHandle*) { return false; }
u64 FilePosition(FileHandle*) { return 0; }
bool FileSeek(FileHandle*, s64, FileSeekOrigin) { return false; }
void FileRewind(FileHandle*) {}
u64 FileRead(void*, u64, u64, FileHandle*) { return 0; }
bool FileFlush(FileHandle*) { return true; }
u64 FileWrite(const void*, u64, u64, FileHandle*) { return 0; }
u64 FileWriteFormatted(FileHandle*, const char*, ...) { return 0; }
u64 FileLength(FileHandle*) { return 0; }
void Log(LogLevel l, const char* f, ...) { if (l < LogLevel::Warn) return; va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); }
Thread* Thread_Create(std::function<void()> f) { return new Thread{std::thread(f)}; }
void Thread_Free(Thread* t) { if (t->t.joinable()) t->t.detach(); delete t; }
void Thread_Wait(Thread* t) { if (t->t.joinable()) t->t.join(); }
Semaphore* Semaphore_Create() { return new Semaphore; }
void Semaphore_Free(Semaphore* s) { delete s; }
void Semaphore_Reset(Semaphore* s) { std::lock_guard<std::mutex> l(s->m); s->n = 0; }
void Semaphore_Wait(Semaphore* s) { std::unique_lock<std::mutex> l(s->m); s->c.wait(l, [s] { return s->n > 0; }); s->n--; }
bool Semaphore_TryWait(Semaphore* s, int ms) { std::unique_lock<std::mutex> l(s->m); if (!s->c.wait_for(l, std::chrono::milliseconds(ms), [s] { return s->n > 0; })) return false; s->n--; return true; }
void Semaphore_Post(Semaphore* s, int n) { { std::lock_guard<std::mutex> l(s->m); s->n += n; } s->c.notify_all(); }
Mutex* Mutex_Create() { return new Mutex; }
void Mutex_Free(Mutex* m) { delete m; }
void Mutex_Lock(Mutex* m) { m->m.lock(); }
void Mutex_Unlock(Mutex* m) { m->m.unlock(); }
bool Mutex_TryLock(Mutex* m) { return m->m.try_lock(); }
void Sleep(u64 us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); }
u64 GetUSCount() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
u64 GetMSCount() { return GetUSCount() / 1000; }
void WriteNDSSave(const u8*, u32, u32, u32, void*) {}
void WriteGBASave(const u8*, u32, u32, u32, void*) {}
void WriteFirmware(const Firmware&, u32, u32, void*) {}
void WriteDateTime(int, int, int, int, int, int, void*) {}
void MP_Begin(void*) {}
void MP_End(void*) {}
int MP_SendPacket(u8*, int, u64, void*) { return 0; }
int MP_RecvPacket(u8*, u64*, void*) { return 0; }
int MP_SendCmd(u8*, int, u64, void*) { return 0; }
int MP_SendReply(u8*, int, u64, u16, void*) { return 0; }
int MP_SendAck(u8*, int, u64, void*) { return 0; }
int MP_RecvHostPacket(u8*, u64*, void*) { return 0; }
u16 MP_RecvReplies(u8*, u64, u16, void*) { return 0; }
int Net_SendPacket(u8*, int, void*) { return 0; }
int Net_RecvPacket(u8*, void*) { return 0; }
void Camera_Start(int, void*) {}
void Camera_Stop(int, void*) {}
void Camera_CaptureFrame(int, u32*, int, int, bool, void*) {}
void Mic_Start(void*) {}
void Mic_Stop(void*) {}
int Mic_ReadInput(s16*, int, void*) { return 0; }
AACDecoder* AAC_Init() { return nullptr; }
void AAC_DeInit(AACDecoder*) {}
bool AAC_Configure(AACDecoder*, int, int) { return false; }
bool AAC_DecodeFrame(AACDecoder*, const void*, int, void*, int) { return false; }
bool Addon_KeyDown(KeyType, void*) { return false; }
void Addon_RumbleStart(u32, void*) {}
void Addon_RumbleStop(void*) {}
float Addon_MotionQuery(MotionQueryType, void*) { return 0; }
DynamicLibrary* DynamicLibrary_Load(const char*) { return nullptr; }
void DynamicLibrary_Unload(DynamicLibrary*) {}
void* DynamicLibrary_LoadFunction(DynamicLibrary*, const char*) { return nullptr; }
}

static std::vector<u8> readAll(const char* p)
{
	std::vector<u8> v; FILE* f = fopen(p, "rb");
	if (!f) { fprintf(stderr, "cannot open %s\n", p); exit(1); }
	fseek(f, 0, SEEK_END); v.resize(ftell(f)); rewind(f);
	if (fread(v.data(), 1, v.size(), f) != v.size()) exit(1);
	fclose(f); return v;
}

int main(int argc, char** argv)
{
	if (argc < 5) { fprintf(stderr, "usage: %s rom movie frames outdir [step]\n", argv[0]); return 2; }
	const std::vector<u8> rom = readAll(argv[1]), mov = readAll(argv[2]);
	const int frames = atoi(argv[3]), step = argc > 5 ? atoi(argv[5]) : 0;
	NDSArgs args;
	auto nds = std::make_unique<NDS>(std::move(args), nullptr);
	NDS::Current = nds.get();
	auto cart = NDSCart::ParseROM(rom.data(), (u32)rom.size());
	if (!cart) { fprintf(stderr, "not a DS game\n"); return 1; }
	nds->SetNDSCart(std::move(cart));
	nds->Reset();
	nds->RTC.SetDateTime(2009, 1, 1, 12, 0, 0);
	nds->SetupDirectBoot("game.nds");
	nds->Start();
	const std::string out = argv[4];
	FILE* crc = fopen((out + "/fcrc.txt").c_str(), "w");
	if (!crc) return 1;
	for (int n = 0; n < frames && !Platform::s_stopped; n++) {
		const size_t at = 8 + 4 * (size_t)n;
		u16 k = 0; const u8* m = at + 4 <= mov.size() ? &mov[at] : nullptr;
		if (m) k = m[0] << 8 | m[1];
		nds->SetKeyMask(~k & 0xFFF);
		if (k & 0x8000) nds->TouchScreen(m[2], m[3]); else nds->ReleaseScreen();
		nds->RunFrame();
		s16 snd[2048 * 2]; int got, peak = 0;
		while ((got = nds->SPU.ReadOutput(snd, 2048)) > 0)
			for (int i = 0; i < got * 2; i++) if (abs(snd[i]) > peak) peak = abs(snd[i]);
		const u32* s[2] = { nds->GPU.Framebuffer[nds->GPU.FrontBuffer][0].get(), nds->GPU.Framebuffer[nds->GPU.FrontBuffer][1].get() };
		u32 h = 2166136261u;
		for (int i = 0; i < 2 * 256 * 192; i++) {
			const u32 c = s[i / 49152][i % 49152];
			h = (h ^ (((c >> 19) & 31) | ((c >> 11) & 31) << 5 | ((c >> 3) & 31) << 10)) * 16777619u;
		}
		fprintf(crc, "fcrc %d %08x\nsnd %d %d\n", n, h, n, peak);
		if (step && n % step == 0) {
			char p[32]; snprintf(p, sizeof p, "/f%05d.ppm", n);
			if (FILE* f = fopen((out + p).c_str(), "wb")) {
				fprintf(f, "P6\n256 384\n255\n");
				for (int i = 0; i < 2 * 256 * 192; i++) {
					const u32 c = s[i / 49152][i % 49152];
					const u8 b[3] = { (u8)(c >> 16), (u8)(c >> 8), (u8)c };
					fwrite(b, 1, 3, f);
				}
				fclose(f);
			}
		}
	}
	fclose(crc);
	fflush(stdout);
	_Exit(0);
}
