#include "pch.h"
#include "hook_lut.h"
#include "hook_log.h"
#include "hook_render.h"
#include "../shared/dwm_hook_lut_bin.h"
#include <cmath>
#include <stdio.h>
#include <stdlib.h>

extern bool isWindows11_25h2;

int numLuts = 0;
lutData* luts = NULL;
int numLutTargets = 0;
void* lutTargets[MAX_LUT_TARGETS] = {};
static SRWLOCK g_lutTargetsLock = SRWLOCK_INIT;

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

lutData* GetLUTDataFromCOverlayContext(void* context, bool hdr)
{
	int left, top;
	GetMonitorPositionFromContext(context, left, top);

	for (int i = 0; i < numLuts; i++)
	{
		if (luts[i].left == left && luts[i].top == top && luts[i].isHdr == hdr)
		{
			return &luts[i];
		}
	}

	// No LUT staged for this monitor position — skip LUT application
	return NULL;
}
