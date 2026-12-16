#include "pch.h"
#include "hook_lut.h"
#include "hook_log.h"
#include "hook_render.h"
#include "../shared/dwm_hook_config.h"
#include "../shared/dwm_hook_lut_bin.h"
#include "../shared/dwm_hook_security.h"
#include <cmath>
#include <stdio.h>
#include <stdlib.h>

extern bool isWindows11_25h2;

int numLuts = 0;
lutData* luts = NULL;
int numLutTargets = 0;
void* lutTargets[MAX_LUT_TARGETS] = {};
static SRWLOCK g_lutTargetsLock = SRWLOCK_INIT;
static SRWLOCK g_lutTableLock = SRWLOCK_INIT;
static SRWLOCK g_hotLutIngestLock = SRWLOCK_INIT;

// Per-(left, top, isHdr) tracking of last processed hot LUT generation so unchanged presents
// take a fast shared-lock path and rejected/applied generations are never re-opened per frame.
struct LiveLutTrack {
	bool used;
	int left, top;
	uint32_t seenGen[2];       // last attempted generation (applied OR refused)
	uint32_t appliedGen[2];    // last successfully applied/cleared generation (for telemetry)
	uint32_t openFailGen[2];   // generation currently retrying transient open failure
	uint8_t  openFailCount[2]; // bounded retries before latching seenGen on missing section
};
static LiveLutTrack g_liveLutTrack[MAX_DWM_HOOK_MONITORS * 2] = {};
static std::atomic<int> g_activeLutCount{ 0 };

unsigned int lut_index(const unsigned int b, const unsigned int g, const unsigned int r, const unsigned int c,
                       const unsigned int lut_size)
{
	return lut_size * lut_size * 4 * b + lut_size * 4 * g + 4 * r + c;
}

// The binary staged LUT (shared/dwm_hook_lut_bin.h), its header already read. Exact size, every RGB finite, every
// alpha 1.0f; on any failure nothing is kept. file is at offset sizeof(DlutBinHeader) on entry.
static bool ParseBinaryLUT(lutData* lut, FILE* file, const DlutBinHeader& header)
{
	if (!DlutBinHeaderValid(&header)) return false;
	const size_t payload = DlutBinPayloadBytes(header.lutSize);
	const size_t expected = DlutBinFileBytes(header.lutSize);
	if (payload == 0 || expected == 0) return false;
	// Exact length: a truncated or padded file is not one the host wrote.
	if (_fseeki64(file, 0, SEEK_END) != 0) return false;
	const __int64 total = _ftelli64(file);
	if (total < 0 || (unsigned __int64)total != (unsigned __int64)expected) return false;
	if (_fseeki64(file, (__int64)sizeof(DlutBinHeader), SEEK_SET) != 0) return false;

	float* rawLut = (float*)malloc(payload);
	if (!rawLut) return false;
	if (fread(rawLut, 1, payload, file) != payload || fgetc(file) != EOF)
	{
		free(rawLut);
		return false;
	}
	const size_t entries = payload / (4 * sizeof(float));
	for (size_t i = 0; i < entries; i++)
	{
		const float* e = rawLut + i * 4;
		if (!std::isfinite(e[0]) || !std::isfinite(e[1]) || !std::isfinite(e[2]) || e[3] != 1.0f)
		{
			free(rawLut);
			return false;
		}
	}
	lut->size = (int)header.lutSize;
	lut->rawLut = rawLut;
	return true;
}

bool ParseLUT(lutData* lut, char* filename)
{
	FILE* file = NULL;
	// The host stages the binary form; a file without its magic is a text .cube, read below as before.
	if (fopen_s(&file, filename, "rb") != 0 || file == NULL) return false;
	{
		DlutBinHeader header;
		const size_t got = fread(&header, 1, sizeof(header), file);
		if (got >= DLUT_BIN_MAGIC_BYTES && DlutBinHasMagic(header.magic))
		{
			// The magic commits to the binary form: a bad one is refused, never re-read as text.
			const bool ok = got == sizeof(header) && ParseBinaryLUT(lut, file, header);
			fclose(file);
			return ok;
		}
	}
	// Text: reopened in text mode, so the text parser sees the file exactly as it always has (CRLF folded).
	fclose(file);
	file = NULL;
	if (fopen_s(&file, filename, "r") != 0 || file == NULL) return false;

	char line[256];
	unsigned int lutSize;

	while (1)
	{
		if (!fgets(line, sizeof(line), file))
		{
			fclose(file);
			return false;
		}
		if (sscanf_s(line, "LUT_3D_SIZE %u", &lutSize) == 1)
		{
			if (lutSize < 2 || lutSize > 128)
			{
				fclose(file);
				return false;
			}
			break;
		}
	}

	float* rawLut = (float*)malloc((size_t)lutSize * lutSize * lutSize * 4 * sizeof(float));
	if (!rawLut)
	{
		fclose(file);
		return false;
	}


	for (unsigned int b = 0; b < lutSize; b++)
	{
		for (unsigned int g = 0; g < lutSize; g++)
		{
			for (unsigned int r = 0; r < lutSize; r++)
			{
				while (1)
				{
					if (!fgets(line, sizeof(line), file))
					{
						fclose(file);
						free(rawLut);
						return false;
					}
					if (((line[0] >= '0' && line[0] <= '9') || line[0] == '-' || line[0] == '+' || line[0] == '.') && line[0] != '#' && line[0] != '\n')
					{
						float red, green, blue;

						if (sscanf_s(line, "%f%f%f", &red, &green, &blue) != 3)
						{
							fclose(file);
							free(rawLut);
							return false;
						}
						if (!std::isfinite(red) || !std::isfinite(green) || !std::isfinite(blue))
						{
							fclose(file);
							free(rawLut);
							return false;
						}
						LUT_ACCESS_INDEX(rawLut, b, g, r, 0, lutSize) = red;
						LUT_ACCESS_INDEX(rawLut, b, g, r, 1, lutSize) = green;
						LUT_ACCESS_INDEX(rawLut, b, g, r, 2, lutSize) = blue;
						LUT_ACCESS_INDEX(rawLut, b, g, r, 3, lutSize) = 1;

						break;
					}
				}
			}
		}
	}
	fclose(file);
	lut->size = lutSize;
	lut->rawLut = rawLut;
	return true;
}

bool AddLUTs(char* folder)
{
	WIN32_FIND_DATAA findData;

	char path[MAX_PATH];
	snprintf(path, sizeof(path), "%s\\*", folder);
	HANDLE hFind = FindFirstFileA(path, &findData);
	if (hFind == INVALID_HANDLE_VALUE) return false;
	do
	{
		if (!(findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
		{
			char filePath[MAX_PATH];
			char* fileName = findData.cFileName;

			snprintf(filePath, sizeof(filePath), "%s\\%s", folder, fileName);

			lutData* tmp = (lutData*)realloc(luts, (size_t)(numLuts + 1) * sizeof(lutData));
			if (!tmp)
			{
				FindClose(hFind);
				return false;
			}
			luts = tmp;
			lutData* lut = &luts[numLuts];
			if (sscanf_s(findData.cFileName, "%d_%d", &lut->left, &lut->top) == 2)
			{
				lut->isHdr = strstr(fileName, "hdr") != NULL;
				lut->textureView = NULL;
				lut->rawLut = NULL;
				lut->liveGen = 0;
				if (!ParseLUT(lut, filePath))
				{
					char warnMsg[MAX_PATH + 64];
					snprintf(warnMsg, sizeof(warnMsg), "WARNING: Skipping unparseable LUT: %s", filePath);
					log_to_file(warnMsg);
					continue;
				}
				numLuts++;
			}
		}
	}
	while (FindNextFileA(hFind, &findData) != 0);
	FindClose(hFind);
	g_activeLutCount.store(numLuts, std::memory_order_release);
	return true;
}

bool IsLUTActive(void* target)
{
	AcquireSRWLockShared(&g_lutTargetsLock);
	bool found = false;
	int n = numLutTargets;
	for (int i = 0; i < n && i < MAX_LUT_TARGETS; i++)
	{
		if (lutTargets[i] == target)
		{
			found = true;
			break;
		}
	}
	ReleaseSRWLockShared(&g_lutTargetsLock);
	return found;
}

void SetLUTActive(void* target)
{
	AcquireSRWLockExclusive(&g_lutTargetsLock);
	bool found = false;
	for (int i = 0; i < numLutTargets && i < MAX_LUT_TARGETS; i++)
	{
		if (lutTargets[i] == target) { found = true; break; }
	}
	if (!found && numLutTargets < MAX_LUT_TARGETS)
	{
		lutTargets[numLutTargets++] = target;
	}
	ReleaseSRWLockExclusive(&g_lutTargetsLock);
}

void UnsetLUTActive(void* target)
{
	AcquireSRWLockExclusive(&g_lutTargetsLock);
	for (int i = 0; i < numLutTargets && i < MAX_LUT_TARGETS; i++)
	{
		if (lutTargets[i] == target)
		{
			// Swap with last, then shrink count. No realloc.
			int last = numLutTargets - 1;
			if (last >= 0 && last < MAX_LUT_TARGETS) {
				lutTargets[i] = lutTargets[last];
				lutTargets[last] = NULL;
			}
			numLutTargets--;
			break;
		}
	}
	ReleaseSRWLockExclusive(&g_lutTargetsLock);
}

void ClearLUTTargets()
{
	AcquireSRWLockExclusive(&g_lutTargetsLock);
	numLutTargets = 0;
	for (int i = 0; i < MAX_LUT_TARGETS; i++) lutTargets[i] = NULL;
	ReleaseSRWLockExclusive(&g_lutTargetsLock);
}

// Create an immutable 3D RGBA32F texture + SRV from validated float data (no throw).
static ID3D11ShaderResourceView* CreateLutSRVFromFloats(ID3D11Device* dev, const float* data, int lutSize)
{
	if (!dev || !data || lutSize < (int)DLUT_BIN_MIN_SIZE || lutSize > (int)DLUT_BIN_MAX_SIZE)
		return NULL;

	D3D11_TEXTURE3D_DESC desc = {};
	desc.Width = (UINT)lutSize;
	desc.Height = (UINT)lutSize;
	desc.Depth = (UINT)lutSize;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA initData = {};
	initData.pSysMem = data;
	initData.SysMemPitch = (UINT)lutSize * 4u * sizeof(float);
	initData.SysMemSlicePitch = (UINT)lutSize * (UINT)lutSize * 4u * sizeof(float);

	ID3D11Texture3D* tex = NULL;
	if (FAILED(dev->CreateTexture3D(&desc, &initData, &tex)) || !tex)
		return NULL;

	ID3D11ShaderResourceView* srv = NULL;
	HRESULT hr = dev->CreateShaderResourceView((ID3D11Resource*)tex, NULL, &srv);
	tex->Release();
	if (FAILED(hr) || !srv)
		return NULL;
	return srv;
}

// SEH-guarded single-read copy of header + payload from a mapped DwmHookLutBlob section (no C++ destructors!).
// Validates values ONLY on the private copy afterward (eliminating shared-memory TOCTOU).
static bool CopyLutBlobSeh(const void* view, size_t mappedBytes, uint32_t expectedGen,
                           int expectedLeft, int expectedTop, uint32_t expectedHdr,
                           DwmHookLutBlob* hdrOut, float** payloadCopyOut)
{
	*payloadCopyOut = NULL;
	float* copy = NULL;
	__try
	{
		if (!view || mappedBytes < sizeof(DwmHookLutBlob)) return false;
		memcpy(hdrOut, view, sizeof(DwmHookLutBlob));
		if (hdrOut->magic != DWM_HOOK_LUT_BLOB_MAGIC ||
		    hdrOut->headerBytes != sizeof(DwmHookLutBlob) ||
		    hdrOut->gen != expectedGen ||
		    hdrOut->left != expectedLeft ||
		    hdrOut->top != expectedTop ||
		    hdrOut->isHdr != expectedHdr)
		{
			return false;
		}
		if (hdrOut->lutSize == 0) {
			return hdrOut->payloadBytes == 0;
		}
		const size_t expectedPayload = DlutBinPayloadBytes(hdrOut->lutSize);
		if (expectedPayload == 0 || hdrOut->payloadBytes != expectedPayload) return false;
		if ((size_t)hdrOut->headerBytes + expectedPayload > mappedBytes) return false;

		copy = (float*)malloc(expectedPayload);
		if (!copy) return false;
		const unsigned char* src = (const unsigned char*)view + hdrOut->headerBytes;
		memcpy(copy, src, expectedPayload);
		*payloadCopyOut = copy;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		if (copy) free(copy);
		*payloadCopyOut = NULL;
		return false;
	}
}

static bool ValidateLutFloats(const float* data, size_t payloadBytes)
{
	const size_t entries = payloadBytes / (4u * sizeof(float));
	for (size_t i = 0; i < entries; i++) {
		const float* e = data + i * 4;
		if (!std::isfinite(e[0]) || !std::isfinite(e[1]) || !std::isfinite(e[2]) ||
		    e[0] < -1e6f || e[0] > 1e6f || e[1] < -1e6f || e[1] > 1e6f || e[2] < -1e6f || e[2] > 1e6f ||
		    e[3] != 1.0f) {
			return false;
		}
	}
	return true;
}

static void WriteLutBlobAckSeh(void* view, uint32_t gen, uint32_t status)
{
	__try
	{
		DwmHookLutBlob* blob = (DwmHookLutBlob*)view;
		blob->ackStatus = status;
		MemoryBarrier();
		InterlockedExchange((volatile LONG*)&blob->ackGen, (LONG)gen);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
	}
}

static LiveLutTrack* FindOrAllocLiveLutTrackLocked(int left, int top)
{
	for (int i = 0; i < MAX_DWM_HOOK_MONITORS * 2; i++) {
		if (g_liveLutTrack[i].used && g_liveLutTrack[i].left == left && g_liveLutTrack[i].top == top)
			return &g_liveLutTrack[i];
	}
	for (int i = 0; i < MAX_DWM_HOOK_MONITORS * 2; i++) {
		if (!g_liveLutTrack[i].used) {
			memset(&g_liveLutTrack[i], 0, sizeof(LiveLutTrack));
			g_liveLutTrack[i].used = true;
			g_liveLutTrack[i].left = left;
			g_liveLutTrack[i].top = top;
			return &g_liveLutTrack[i];
		}
	}
	return NULL;
}

static void RecomputeActiveLutCountLocked()
{
	int count = 0;
	for (int i = 0; i < numLuts; i++) {
		if (luts[i].size > 0 && (luts[i].textureView != NULL || luts[i].rawLut != NULL))
			count++;
	}
	g_activeLutCount.store(count, std::memory_order_release);
}

void SyncHotLutDelivery(ID3D11Device* dev, int left, int top, uint32_t hostPid, const uint32_t lutGen[2])
{
	if (!dev || hostPid == 0 || (lutGen[0] == 0 && lutGen[1] == 0)) return;

	// Fast check under shared lock: almost every Present sees unchanged generations.
	uint32_t wantModes[2] = { 0, 0 };
	AcquireSRWLockShared(&g_lutTableLock);
	bool foundTrack = false;
	for (int i = 0; i < MAX_DWM_HOOK_MONITORS * 2; i++) {
		if (g_liveLutTrack[i].used && g_liveLutTrack[i].left == left && g_liveLutTrack[i].top == top) {
			foundTrack = true;
			if (lutGen[0] != 0 && lutGen[0] != g_liveLutTrack[i].seenGen[0]) wantModes[0] = lutGen[0];
			if (lutGen[1] != 0 && lutGen[1] != g_liveLutTrack[i].seenGen[1]) wantModes[1] = lutGen[1];
			break;
		}
	}
	if (!foundTrack) {
		wantModes[0] = lutGen[0];
		wantModes[1] = lutGen[1];
	}
	ReleaseSRWLockShared(&g_lutTableLock);
	if (wantModes[0] == 0 && wantModes[1] == 0) return;

	// Serialize delivery ingestion off g_lutTableLock so other monitors' AcquireMonitorLutSRV never blocks
	// while a 33^3/65^3/128^3 texture is validated and uploaded.
	if (!TryAcquireSRWLockExclusive(&g_hotLutIngestLock)) return;

	for (int mode = 0; mode < 2; mode++) {
		const uint32_t wantGen = wantModes[mode];
		if (wantGen == 0) continue;

		// Re-check seenGen under shared lock in case another thread finished this generation just before us.
		bool alreadySeen = false;
		AcquireSRWLockShared(&g_lutTableLock);
		for (int i = 0; i < MAX_DWM_HOOK_MONITORS * 2; i++) {
			if (g_liveLutTrack[i].used && g_liveLutTrack[i].left == left && g_liveLutTrack[i].top == top) {
				alreadySeen = (g_liveLutTrack[i].seenGen[mode] == wantGen);
				break;
			}
		}
		ReleaseSRWLockShared(&g_lutTableLock);
		if (alreadySeen) continue;

		wchar_t secName[128];
#ifdef DLUT_HOOK_TESTING
		// Unelevated test harness runs without SeCreateGlobalPrivilege; use Local\ in tests only.
		swprintf_s(secName, L"Local\\DesktopLUT_DwmHook_LutBlob_%lu_%lu", (unsigned long)hostPid, (unsigned long)wantGen);
#else
		swprintf_s(secName, DWM_HOOK_LUT_BLOB_NAME_FMT, (unsigned long)hostPid, (unsigned long)wantGen);
#endif
		// Open with FILE_MAP_READ | FILE_MAP_WRITE only (no READ_CONTROL — SectionShared ACE grants 0x7 to
		// Window Managers S-1-5-90-0; Global\DesktopLUT_DwmHook_Config is already the root of trust).
		HANDLE hMap = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, secName);
		if (!hMap) {
			const DWORD err = GetLastError();
			bool exhausted = false;
			AcquireSRWLockExclusive(&g_lutTableLock);
			LiveLutTrack* tr = FindOrAllocLiveLutTrackLocked(left, top);
			if (tr) {
				if (tr->openFailGen[mode] != wantGen) {
					tr->openFailGen[mode] = wantGen;
					tr->openFailCount[mode] = 1;
				} else if (++tr->openFailCount[mode] >= 3) {
					tr->seenGen[mode] = wantGen;
					exhausted = true;
				}
			}
			ReleaseSRWLockExclusive(&g_lutTableLock);
			if (exhausted) {
				char msg[160];
				snprintf(msg, sizeof(msg), "Hot LUT: pos(%d,%d) %s gen %u section not opened after retries (err %lu)",
					left, top, mode ? "HDR" : "SDR", wantGen, err);
				log_to_file(msg);
			}
			continue;
		}

		void* view = MapViewOfFile(hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
		if (!view) {
			CloseHandle(hMap);
			AcquireSRWLockExclusive(&g_lutTableLock);
			if (LiveLutTrack* tr = FindOrAllocLiveLutTrackLocked(left, top)) tr->seenGen[mode] = wantGen;
			ReleaseSRWLockExclusive(&g_lutTableLock);
			continue;
		}
		MEMORY_BASIC_INFORMATION mbi = {};
		const size_t mappedBytes = (VirtualQuery(view, &mbi, sizeof(mbi)) == sizeof(mbi)) ? mbi.RegionSize : 0u;

		DwmHookLutBlob hdr = {};
		float* payloadCopy = NULL;
		bool valid = CopyLutBlobSeh(view, mappedBytes, wantGen, left, top, (uint32_t)mode, &hdr, &payloadCopy);
		if (valid && hdr.lutSize > 0) {
			valid = (payloadCopy != NULL) && ValidateLutFloats(payloadCopy, hdr.payloadBytes);
		}
		if (!valid) {
			if (payloadCopy) { free(payloadCopy); payloadCopy = NULL; }
			AcquireSRWLockExclusive(&g_lutTableLock);
			if (LiveLutTrack* tr = FindOrAllocLiveLutTrackLocked(left, top)) tr->seenGen[mode] = wantGen;
			ReleaseSRWLockExclusive(&g_lutTableLock);
			WriteLutBlobAckSeh(view, wantGen, DWM_HOOK_LUT_ACK_REFUSED);
			UnmapViewOfFile(view);
			CloseHandle(hMap);
			char msg[160];
			snprintf(msg, sizeof(msg), "Hot LUT: pos(%d,%d) %s gen %u validation failed — refused",
				left, top, mode ? "HDR" : "SDR", wantGen);
			log_to_file(msg);
			continue;
		}

		if (hdr.lutSize == 0) {
			ID3D11ShaderResourceView* oldSrv = NULL;
			float* oldRaw = NULL;
			AcquireSRWLockExclusive(&g_lutTableLock);
			for (int i = 0; i < numLuts; i++) {
				if (luts[i].left == left && luts[i].top == top && luts[i].isHdr == (mode != 0)) {
					oldSrv = luts[i].textureView; luts[i].textureView = NULL;
					oldRaw = luts[i].rawLut;      luts[i].rawLut = NULL;
					luts[i].size = 0;
					luts[i].liveGen = wantGen;
					break;
				}
			}
			RecomputeActiveLutCountLocked();
			if (LiveLutTrack* tr = FindOrAllocLiveLutTrackLocked(left, top)) {
				tr->seenGen[mode] = wantGen;
				tr->appliedGen[mode] = wantGen;
			}
			ReleaseSRWLockExclusive(&g_lutTableLock);

			if (oldSrv) oldSrv->Release();
			if (oldRaw) free(oldRaw);
			WriteLutBlobAckSeh(view, wantGen, DWM_HOOK_LUT_ACK_CLEARED);
			UnmapViewOfFile(view);
			CloseHandle(hMap);
			char msg[160];
			snprintf(msg, sizeof(msg), "Hot LUT: pos(%d,%d) %s cleared live (gen %u)", left, top, mode ? "HDR" : "SDR", wantGen);
			log_to_file(msg);
			continue;
		}

		// Build new GPU 3D texture + SRV completely off g_lutTableLock.
		ID3D11ShaderResourceView* newSrv = CreateLutSRVFromFloats(dev, payloadCopy, (int)hdr.lutSize);
		free(payloadCopy);
		payloadCopy = NULL;
		if (!newSrv) {
			AcquireSRWLockExclusive(&g_lutTableLock);
			if (LiveLutTrack* tr = FindOrAllocLiveLutTrackLocked(left, top)) tr->seenGen[mode] = wantGen;
			ReleaseSRWLockExclusive(&g_lutTableLock);
			WriteLutBlobAckSeh(view, wantGen, DWM_HOOK_LUT_ACK_REFUSED);
			UnmapViewOfFile(view);
			CloseHandle(hMap);
			char msg[160];
			snprintf(msg, sizeof(msg), "Hot LUT: pos(%d,%d) %s gen %u D3D11 3D texture creation failed — kept previous LUT",
				left, top, mode ? "HDR" : "SDR", wantGen);
			log_to_file(msg);
			continue;
		}

		// Short exclusive lock strictly for the pointer swap into luts[].
		ID3D11ShaderResourceView* oldSrv = NULL;
		float* oldRaw = NULL;
		bool installed = false;
		AcquireSRWLockExclusive(&g_lutTableLock);
		lutData* slot = NULL;
		for (int i = 0; i < numLuts; i++) {
			if (luts[i].left == left && luts[i].top == top && luts[i].isHdr == (mode != 0)) {
				slot = &luts[i];
				break;
			}
		}
		if (!slot) {
			lutData* grown = (lutData*)realloc(luts, (size_t)(numLuts + 1) * sizeof(lutData));
			if (grown) {
				luts = grown;
				slot = &luts[numLuts++];
				slot->left = left;
				slot->top = top;
				slot->isHdr = (mode != 0);
				slot->textureView = NULL;
				slot->rawLut = NULL;
			}
		}
		if (slot) {
			oldSrv = slot->textureView;
			oldRaw = slot->rawLut;
			slot->textureView = newSrv;
			slot->rawLut = NULL;
			slot->size = (int)hdr.lutSize;
			slot->liveGen = wantGen;
			RecomputeActiveLutCountLocked();
			if (LiveLutTrack* tr = FindOrAllocLiveLutTrackLocked(left, top)) {
				tr->seenGen[mode] = wantGen;
				tr->appliedGen[mode] = wantGen;
			}
			installed = true;
		} else {
			if (LiveLutTrack* tr = FindOrAllocLiveLutTrackLocked(left, top)) tr->seenGen[mode] = wantGen;
		}
		ReleaseSRWLockExclusive(&g_lutTableLock);

		if (installed) {
			if (oldSrv) oldSrv->Release();
			if (oldRaw) free(oldRaw);
			WriteLutBlobAckSeh(view, wantGen, DWM_HOOK_LUT_ACK_APPLIED);
			UnmapViewOfFile(view);
			CloseHandle(hMap);
			char msg[160];
			snprintf(msg, sizeof(msg), "Hot LUT: pos(%d,%d) %s swapped live (%u^3, gen %u, zero re-inject)",
				left, top, mode ? "HDR" : "SDR", hdr.lutSize, wantGen);
			log_to_file(msg);
		} else {
			newSrv->Release();
			WriteLutBlobAckSeh(view, wantGen, DWM_HOOK_LUT_ACK_REFUSED);
			UnmapViewOfFile(view);
			CloseHandle(hMap);
		}
	}

	ReleaseSRWLockExclusive(&g_hotLutIngestLock);
}

BoundLut AcquireMonitorLutSRV(ID3D11Device* dev, int left, int top, bool hdr)
{
	BoundLut out = { NULL, 0, 0 };
	AcquireSRWLockShared(&g_lutTableLock);
	for (int i = 0; i < numLuts; i++) {
		if (luts[i].left == left && luts[i].top == top && luts[i].isHdr == hdr && luts[i].size > 0) {
			if (luts[i].textureView) {
				out.srv = luts[i].textureView;
				out.srv->AddRef();
				out.size = luts[i].size;
				out.cacheKey = (uintptr_t)out.srv ^ ((uintptr_t)luts[i].liveGen << 1);
				ReleaseSRWLockShared(&g_lutTableLock);
				return out;
			}
			if (luts[i].rawLut && dev) {
				// Lazy upload of attach-staged LUT if InitializeStuff ran before or slot was not yet uploaded.
				ReleaseSRWLockShared(&g_lutTableLock);
				AcquireSRWLockExclusive(&g_lutTableLock);
				for (int j = 0; j < numLuts; j++) {
					if (luts[j].left == left && luts[j].top == top && luts[j].isHdr == hdr && luts[j].size > 0) {
						if (!luts[j].textureView && luts[j].rawLut) {
							luts[j].textureView = CreateLutSRVFromFloats(dev, luts[j].rawLut, luts[j].size);
							if (luts[j].textureView) { free(luts[j].rawLut); luts[j].rawLut = NULL; }
						}
						if (luts[j].textureView) {
							out.srv = luts[j].textureView;
							out.srv->AddRef();
							out.size = luts[j].size;
							out.cacheKey = (uintptr_t)out.srv ^ ((uintptr_t)luts[j].liveGen << 1);
						}
						break;
					}
				}
				ReleaseSRWLockExclusive(&g_lutTableLock);
				return out;
			}
			break;
		}
	}
	ReleaseSRWLockShared(&g_lutTableLock);
	return out;
}

int GetActiveLutCount()
{
	return g_activeLutCount.load(std::memory_order_acquire);
}

void GetAppliedLutGens(int left, int top, uint32_t outGen[2])
{
	outGen[0] = outGen[1] = 0;
	AcquireSRWLockShared(&g_lutTableLock);
	for (int i = 0; i < MAX_DWM_HOOK_MONITORS * 2; i++) {
		if (g_liveLutTrack[i].used && g_liveLutTrack[i].left == left && g_liveLutTrack[i].top == top) {
			outGen[0] = g_liveLutTrack[i].appliedGen[0];
			outGen[1] = g_liveLutTrack[i].appliedGen[1];
			break;
		}
	}
	ReleaseSRWLockShared(&g_lutTableLock);
}

void HasMonitorLutForModes(int left, int top, bool& hasSdr, bool& hasHdr)
{
	hasSdr = false;
	hasHdr = false;
	AcquireSRWLockShared(&g_lutTableLock);
	for (int i = 0; i < numLuts; i++) {
		if (luts[i].left == left && luts[i].top == top && luts[i].size > 0 &&
		    (luts[i].textureView != NULL || luts[i].rawLut != NULL)) {
			if (luts[i].isHdr) hasHdr = true;
			else hasSdr = true;
		}
	}
	ReleaseSRWLockShared(&g_lutTableLock);
}

void UploadInitialLuts(ID3D11Device* dev)
{
	if (!dev) return;
	AcquireSRWLockExclusive(&g_lutTableLock);
	for (int i = 0; i < numLuts; i++) {
		lutData* lut = &luts[i];
		if (lut->textureView || !lut->rawLut || lut->size <= 0) continue;
		ID3D11ShaderResourceView* srv = CreateLutSRVFromFloats(dev, lut->rawLut, lut->size);
		free(lut->rawLut);
		lut->rawLut = NULL;
		if (!srv) {
			char msg[160];
			snprintf(msg, sizeof(msg), "WARNING: Skipping staged LUT at (%d,%d) %s (%d^3) — 3D texture creation failed",
				lut->left, lut->top, lut->isHdr ? "HDR" : "SDR", lut->size);
			log_to_file(msg);
			lut->size = 0;
			continue;
		}
		lut->textureView = srv;
	}
	RecomputeActiveLutCountLocked();
	ReleaseSRWLockExclusive(&g_lutTableLock);
}

void ReleaseAllLuts()
{
	AcquireSRWLockExclusive(&g_lutTableLock);
	int oldNumLuts = numLuts;
	lutData* oldLuts = luts;
	numLuts = 0;
	luts = NULL;
	g_activeLutCount.store(0, std::memory_order_release);
	memset(g_liveLutTrack, 0, sizeof(g_liveLutTrack));
	ReleaseSRWLockExclusive(&g_lutTableLock);

	ClearLUTTargets();
	for (int i = 0; i < oldNumLuts; i++) {
		if (oldLuts[i].rawLut) free(oldLuts[i].rawLut);
		if (oldLuts[i].textureView) oldLuts[i].textureView->Release();
	}
	free(oldLuts);
}
