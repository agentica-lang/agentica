/* Deterministic native enumeration/open races, confined to Actions scratch.
 * Interposition belongs only to this test binary; production has no test hooks. */
#ifdef _WIN32
#include "../file_io.h"
#include "remove_sandbox.h"
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <uv.h>
#include <windows.h>
#include <wchar.h>

typedef union { uint64_t alignment; unsigned char bytes[512]; } directory_snapshot;

static wchar_t victim[4096], away[4096], outside[4096];
static directory_snapshot snapshot;
static size_t snapshot_size;
static unsigned race_mode, intercepted;
static bool forbid_open;
static void (*during_removal)(void);

static HANDLE WINAPI guarded_open(LPCWSTR path, DWORD access, DWORD sharing,
                                  LPSECURITY_ATTRIBUTES security, DWORD creation,
                                  DWORD attributes, HANDLE template_file) {
  assert(!forbid_open);
  return CreateFileW(path, access, sharing, security, creation, attributes, template_file);
}

static BOOL WINAPI enumerate_then_replace(HANDLE file, FILE_INFO_BY_HANDLE_CLASS kind,
                                         LPVOID buffer, DWORD size) {
  if (during_removal) {
    void (*act)(void) = during_removal;
    during_removal = NULL;
    act();
  }
  if (race_mode && (kind == FileIdBothDirectoryRestartInfo || kind == FileIdBothDirectoryInfo)) {
    assert(size >= snapshot_size);
    memcpy(buffer, snapshot.bytes, snapshot_size);
    race_mode = 0;
    intercepted++;
    return TRUE;
  }
  return GetFileInformationByHandleEx(file, kind, buffer, size);
}

#define GetFileInformationByHandleEx enumerate_then_replace
#define CreateFileW guarded_open
#include "../file_windows.c"
#undef CreateFileW
#undef GetFileInformationByHandleEx

/* Capture a real NTFS enumeration before replacing the entry. Replay only
   this stale result: native write-denying ancestor handles can block a live
   rename, but the walker must also reject a stale filesystem snapshot. */
static void capture_entry(const wchar_t *tree) {
  HANDLE directory = CreateFileW(tree, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  assert(directory != INVALID_HANDLE_VALUE);
  /* The union gives the buffer the 8-byte alignment of FILE_ID_BOTH_DIR_INFO. */
  union { uint64_t alignment; unsigned char bytes[65536]; } buffer;
  bool found = false;
  while (!found && GetFileInformationByHandleEx(directory, FileIdBothDirectoryInfo, buffer.bytes, sizeof buffer.bytes)) {
    FILE_ID_BOTH_DIR_INFO *entry = (FILE_ID_BOTH_DIR_INFO *)buffer.bytes;
    for (;;) {
      if (entry->FileNameLength == 4 * sizeof(wchar_t) && wmemcmp(entry->FileName, L"swap", 4) == 0) {
        snapshot_size = offsetof(FILE_ID_BOTH_DIR_INFO, FileName) + entry->FileNameLength;
        assert(snapshot_size <= sizeof snapshot.bytes);
        memcpy(snapshot.bytes, entry, snapshot_size);
        ((FILE_ID_BOTH_DIR_INFO *)snapshot.bytes)->NextEntryOffset = 0;
        found = true;
        break;
      }
      if (!entry->NextEntryOffset) break;
      entry = (FILE_ID_BOTH_DIR_INFO *)((unsigned char *)entry + entry->NextEntryOffset);
    }
  }
  assert(found);
  assert(CloseHandle(directory));
}

static void child_path(wchar_t *result, const wchar_t *parent, const wchar_t *name) {
  int length = swprintf(result, 4096, L"%ls\\%ls", parent, name);
  assert(length > 0 && length < 4096);
}

static wchar_t shared[4096], incoming[4096], placed[4096];

static void make_file(const wchar_t *path) {
  HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  assert(file != INVALID_HANDLE_VALUE);
  DWORD written;
  assert(WriteFile(file, "content", 7, &written, NULL) && written == 7);
  assert(CloseHandle(file));
}

static int remove_wide(const wchar_t *path) {
  char text[16384];
  assert(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, text, sizeof text, NULL, NULL));
  char *failed = NULL;
  int result = agc_fs_remove_tree(text, &failed);
  free(failed);
  return result;
}

static bool rename_wide(const wchar_t *from, const wchar_t *to) {
  char source[16384], target[16384];
  assert(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, from, -1, source, sizeof source, NULL, NULL));
  assert(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, to, -1, target, sizeof target, NULL, NULL));
  return agc_fs_rename_noreplace(source, target) == 0;
}

/* Runs while the removal of shared/tree holds `shared`: a rename into it works, and what a swap of `shared` for a link
   needs first, a handle that can move or delete it, is refused. */
static void rename_into_held_parent(void) {
  assert(rename_wide(incoming, placed));
  HANDLE mover = CreateFileW(shared, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  assert(mover == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION);
}

static void check_renames_beside_a_removal(const wchar_t *root) {
  wchar_t tree[4096], library[4096], self[4096];
  child_path(shared, root, L"shared");
  child_path(tree, shared, L"tree");
  child_path(incoming, root, L"incoming");
  child_path(placed, shared, L"placed");
  assert(CreateDirectoryW(shared, NULL) && CreateDirectoryW(tree, NULL));
  make_file(incoming);
  during_removal = rename_into_held_parent;
  assert(remove_wide(tree) == 0);
  assert(during_removal == NULL);
  assert(GetFileAttributesW(tree) == INVALID_FILE_ATTRIBUTES);

  /* A removed file that a reader still has open frees its name, and the reader keeps the data. */
  HANDLE reader = CreateFileW(placed, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  assert(reader != INVALID_HANDLE_VALUE);
  make_file(incoming);
  assert(remove_wide(placed) == 0);
  assert(rename_wide(incoming, placed));
  char data[7];
  DWORD count;
  assert(ReadFile(reader, data, sizeof data, &count, NULL) && count == sizeof data);
  assert(memcmp(data, "content", sizeof data) == 0);
  assert(CloseHandle(reader));

  /* A loaded image is still refused and keeps its name. */
  child_path(library, shared, L"loaded.exe");
  DWORD length = GetModuleFileNameW(NULL, self, 4096);
  assert(length > 0 && length < 4096);
  assert(CopyFileW(self, library, TRUE));
  HMODULE image = LoadLibraryExW(library, NULL, DONT_RESOLVE_DLL_REFERENCES);
  assert(image != NULL);
  assert(remove_wide(library) != 0);
  assert(GetFileAttributesW(library) != INVALID_FILE_ATTRIBUTES);
  assert(FreeLibrary(image));

  assert(remove_wide(shared) == 0);
  assert(GetFileAttributesW(shared) == INVALID_FILE_ATTRIBUTES);
}

int main(void) {
  const char *scratch = getenv("AGENTICA_REMOVE_TEST_SCRATCH");
  if (!agc_test_remove_sandbox(scratch)) return 1;
  /* Refusal must happen before any filesystem open, even if the validator
     regresses. The guard aborts instead of allowing access to a real root. */
  const char *roots[] = {"C:", "C:/", "C:\\", "\\\\server", "\\\\server\\share",
                        "\\\\server\\share\\", "//server/share/"};
  forbid_open = true;
  for (size_t k = 0; k < sizeof roots / sizeof roots[0]; k++) {
    char *failed = NULL;
    assert(agc_fs_remove_tree(roots[k], &failed) == AGC_FS_REMOVE_REFUSED);
    assert(failed == NULL);
  }
  forbid_open = false;
  assert(!remove_valid_component(L".", 1));
  assert(!remove_valid_component(L"..", 2));
  assert(!remove_valid_component(L"file:stream", 11));
  char pattern[4200];
  assert(snprintf(pattern, sizeof pattern, "%s/agentica-races-XXXXXX", scratch) > 0);
  uv_fs_t request;
  assert(uv_fs_mkdtemp(NULL, &request, pattern, NULL) == 0);
  char *directory = strdup(request.path);
  assert(directory);
  uv_fs_req_cleanup(&request);
  wchar_t root[4096], tree[4096], sentinel[4096];
  assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, directory, -1, root, 4096));
  child_path(tree, root, L"tree");
  child_path(victim, tree, L"swap");
  child_path(away, root, L"away");
  child_path(outside, root, L"outside");
  child_path(sentinel, outside, L"keep");
  assert(CreateDirectoryW(outside, NULL));
  HANDLE keep = CreateFileW(sentinel, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  assert(keep != INVALID_HANDLE_VALUE);
  DWORD transferred;
  assert(WriteFile(keep, "preserve", 8, &transferred, NULL) && transferred == 8);
  BY_HANDLE_FILE_INFORMATION before, after;
  assert(GetFileInformationByHandle(keep, &before));
  for (unsigned mode = 1; mode <= 3; mode++) {
    assert(CreateDirectoryW(tree, NULL));
    assert(CreateDirectoryW(victim, NULL));
    capture_entry(tree);
    assert(MoveFileW(victim, away));
    if (mode == 2) assert(CreateDirectoryW(victim, NULL));
    if (mode == 3) assert(CreateSymbolicLinkW(victim, outside, SYMBOLIC_LINK_FLAG_DIRECTORY | 2));
    char tree_utf8[16384];
    assert(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, tree, -1,
                              tree_utf8, sizeof tree_utf8, NULL, NULL));
    race_mode = mode;
    char *failed = NULL;
    int result = agc_fs_remove_tree(tree_utf8, &failed);
    assert(intercepted == mode && race_mode == 0);
    if (mode == 1) {
      assert(result == 0 && failed == NULL);
      assert(GetFileAttributesW(tree) == INVALID_FILE_ATTRIBUTES);
    } else {
      assert(result == EBUSY && failed != NULL && strstr(failed, "swap"));
      assert(GetFileAttributesW(victim) != INVALID_FILE_ATTRIBUTES);
      assert(RemoveDirectoryW(victim));
      assert(RemoveDirectoryW(tree));
    }
    free(failed);
    assert(RemoveDirectoryW(away));
    assert(GetFileInformationByHandle(keep, &after));
    assert(before.nFileIndexHigh == after.nFileIndexHigh && before.nFileIndexLow == after.nFileIndexLow);
    assert(SetFilePointer(keep, 0, NULL, FILE_BEGIN) != INVALID_SET_FILE_POINTER);
    char data[8];
    assert(ReadFile(keep, data, sizeof data, &transferred, NULL) && transferred == sizeof data);
    assert(memcmp(data, "preserve", sizeof data) == 0);
  }
  check_renames_beside_a_removal(root);
  assert(CloseHandle(keep));
  assert(DeleteFileW(sentinel));
  assert(RemoveDirectoryW(outside));
  assert(RemoveDirectoryW(root));
  free(directory);
  puts("Windows deterministic remove races passed (vanish, directory, symlink, rename beside a removal)");
  return 0;
}
#else
#include <stdio.h>
int main(void) {
  puts("Windows remove races: native Windows only");
  return 0;
}
#endif
