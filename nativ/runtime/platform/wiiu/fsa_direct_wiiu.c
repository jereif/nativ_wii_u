/* File requests sent to /dev/fsa by us (2026-12-03). Aroma's ContentRedirection module patches coreinit's FSA file
 * functions and passes every call through a thread of its own (priority 0, on the caller's core) before the real one;
 * on the console that core stopped for good with that thread running, twice caught over the network log. The module
 * patches neither IOS_Ioctl nor IOS_Ioctlv (its src/main.cpp and FSAReplacements.cpp), so here the requests are built
 * as coreinit builds them (layouts: wut's coreinit/filesystem_fsa.h; vectors: decaf-emu's coreinit_fsa_shim.cpp) and
 * sent on the FSA client's handle. The same handle, so the same mounts and rights.
 * Called only from the "nativ files" thread (fsio_wiiu.c): one request buffer, no locks. */
#include <coreinit/filesystem_fsa.h>
#include <coreinit/ios.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

static FSAShimBuffer shim __attribute__((aligned(64)));
static uint32_t odd_errors;

static void req_clear(void) { memset(&shim.request, 0, sizeof shim.request); memset(&shim.response, 0, sizeof shim.response); }
static int result_of(int r, int command) {
	if (r >= 0 || r <= -0x30000) return r;   /* (success, or the file system's own error) */
	if (odd_errors++ < 20) fprintf(stderr, "wiiu: file request %#x: IOS error %d\n", command, r);
	return FS_ERROR_MEDIA_ERROR;
}
static int send(int client, int command) {
	return result_of(IOS_Ioctl(client, command, &shim.request, sizeof shim.request, &shim.response, sizeof shim.response), command);
}
static int put_path(char *to, const char *path) {
	const size_t n = strlen(path); if (n > FS_MAX_PATH) return 0;
	memcpy(to, path, n + 1); return 1;
}
#define PATH(field, p) do { if (!put_path(shim.request.field, (p))) return FS_ERROR_INVALID_PATH; } while (0)

int fsad_ChangeDir(int c, const char *path) { req_clear(); PATH(changeDir.path, path); return send(c, 0x5); }
int fsad_MakeDir(int c, const char *path, uint32_t mode) { req_clear(); PATH(makeDir.path, path); shim.request.makeDir.permission = mode; return send(c, 0x7); }
int fsad_Remove(int c, const char *path) { req_clear(); PATH(remove.path, path); return send(c, 0x8); }
int fsad_Rename(int c, const char *from, const char *to) { req_clear(); PATH(rename.oldPath, from); PATH(rename.newPath, to); return send(c, 0x9); }
int fsad_OpenDir(int c, const char *path, uint32_t *handle) {
	req_clear(); PATH(openDir.path, path); shim.response.openDir.handle = (FSADirectoryHandle)-1;
	const int r = send(c, 0xA); if (r >= 0) *handle = (uint32_t)shim.response.openDir.handle; return r;
}
int fsad_ReadDir(int c, uint32_t handle, FSADirectoryEntry *entry) {
	req_clear(); shim.request.readDir.handle = (FSADirectoryHandle)handle;
	const int r = send(c, 0xB); if (r >= 0) memcpy(entry, &shim.response.readDir.entry, sizeof *entry); return r;
}
int fsad_RewindDir(int c, uint32_t handle) { req_clear(); shim.request.rewindDir.handle = (FSADirectoryHandle)handle; return send(c, 0xC); }
int fsad_CloseDir(int c, uint32_t handle) { req_clear(); shim.request.closeDir.handle = (FSADirectoryHandle)handle; return send(c, 0xD); }
int fsad_OpenFileEx(int c, const char *path, const char *mode, uint32_t create_mode, uint32_t open_flag, uint32_t prealloc, uint32_t *handle) {
	req_clear(); PATH(openFile.path, path);
	if (strlen(mode) >= FS_MODE_LENGTH) return FS_ERROR_INVALID_PARAM;
	strcpy(shim.request.openFile.mode, mode);
	shim.request.openFile.unk0x290 = create_mode; shim.request.openFile.unk0x294 = open_flag; shim.request.openFile.unk0x298 = prealloc;
	shim.response.openFile.handle = (FSAFileHandle)-1;
	const int r = send(c, 0xE); if (r >= 0) *handle = (uint32_t)shim.response.openFile.handle; return r;
}
static int transfer(int c, int command, void *buffer, uint32_t size, uint32_t count, uint32_t vec_in, uint32_t vec_out) {
	memset(shim.ioctlvVec, 0, sizeof shim.ioctlvVec);
	shim.ioctlvVec[0].vaddr = &shim.request;  shim.ioctlvVec[0].len = sizeof shim.request;
	shim.ioctlvVec[1].vaddr = buffer;         shim.ioctlvVec[1].len = size * count;
	shim.ioctlvVec[2].vaddr = &shim.response; shim.ioctlvVec[2].len = sizeof shim.response;
	return result_of(IOS_Ioctlv(c, command, vec_in, vec_out, shim.ioctlvVec), command);
}
int fsad_ReadFile(int c, void *buffer, uint32_t size, uint32_t count, uint32_t handle, uint32_t flags) {
	if ((uintptr_t)buffer & 0x3f) return FS_ERROR_INVALID_ALIGNMENT;   /* (coreinit's own demand: wut's files align) */
	req_clear();
	shim.request.readFile.buffer = (uint8_t *)buffer; shim.request.readFile.size = size; shim.request.readFile.count = count;
	shim.request.readFile.handle = (FSAFileHandle)handle; shim.request.readFile.readFlags = (FSAReadFlag)(flags & ~1u);
	return transfer(c, 0xF, buffer, size, count, 1, 2);
}
int fsad_WriteFile(int c, void *buffer, uint32_t size, uint32_t count, uint32_t handle, uint32_t flags) {
	if ((uintptr_t)buffer & 0x3f) return FS_ERROR_INVALID_ALIGNMENT;
	req_clear();
	shim.request.writeFile.buffer = (const uint8_t *)buffer; shim.request.writeFile.size = size; shim.request.writeFile.count = count;
	shim.request.writeFile.handle = (FSAFileHandle)handle; shim.request.writeFile.writeFlags = (FSAWriteFlag)(flags & ~1u);
	return transfer(c, 0x10, buffer, size, count, 2, 1);
}
int fsad_SetPosFile(int c, uint32_t handle, uint32_t pos) { req_clear(); shim.request.setPosFile.handle = (FSAFileHandle)handle; shim.request.setPosFile.pos = pos; return send(c, 0x12); }
int fsad_GetStatFile(int c, uint32_t handle, FSAStat *st) {
	req_clear(); shim.request.statFile.handle = (FSAFileHandle)handle;
	const int r = send(c, 0x14); if (r >= 0) memcpy(st, &shim.response.statFile.stat, sizeof *st); return r;
}
int fsad_CloseFile(int c, uint32_t handle) { req_clear(); shim.request.closeFile.handle = (FSAFileHandle)handle; return send(c, 0x15); }
int fsad_FlushFile(int c, uint32_t handle) { req_clear(); shim.request.flushFile.handle = (FSAFileHandle)handle; return send(c, 0x17); }
int fsad_GetStat(int c, const char *path, FSAStat *st) {
	req_clear(); PATH(getInfoByQuery.path, path); shim.request.getInfoByQuery.type = FSA_QUERY_INFO_STAT;
	const int r = send(c, 0x18); if (r >= 0) memcpy(st, &shim.response.getInfoByQuery.stat, sizeof *st); return r;
}
int fsad_TruncateFile(int c, uint32_t handle) { req_clear(); shim.request.truncateFile.handle = (FSAFileHandle)handle; return send(c, 0x1A); }
