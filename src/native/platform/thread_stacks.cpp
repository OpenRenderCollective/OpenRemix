#include "platform/watchdog.h"
#include <iterator>
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace remix::watch {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  namespace {
    constexpr DWORD access = THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION;
    constexpr uint32_t mostCalls = 40;
    using NextThread = LONG(NTAPI *)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, HANDLE *);

    // Memory that may be gone or not readable.
    bool read(uint64_t from, void *to, size_t size) {
      SIZE_T done = 0;
      return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(from), to, size, &done) &&
             done == size;
    }
    template <class T> bool read(uint64_t from, T &to) { return read(from, &to, sizeof(T)); }

    // The library that code belongs to, 0 for none (or code made at run time).
    struct Code {
      uint64_t begin = 0, end = 0, library = 0;
      uint64_t of(uint64_t address) {
        if (address >= begin && address < end)
          return library;
        MEMORY_BASIC_INFORMATION region;
        if (!VirtualQuery(reinterpret_cast<const void *>(address), &region, sizeof(region)))
          return 0;
        constexpr DWORD runs = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        begin = reinterpret_cast<uint64_t>(region.BaseAddress);
        end = begin + region.RegionSize;
        library = region.State == MEM_COMMIT && region.Type == MEM_IMAGE && (region.Protect & runs)
                      ? reinterpret_cast<uint64_t>(region.AllocationBase)
                      : 0;
        return library;
      }
    };

    // Its name from its own header: GetModuleFileName takes the loader's lock.
    void place(uint64_t address, uint64_t library, Text &out) {
      char name[48] = {};
      IMAGE_DOS_HEADER dos;
      IMAGE_NT_HEADERS64 header;
      IMAGE_EXPORT_DIRECTORY exports;
      if (read(library, dos) && dos.e_magic == IMAGE_DOS_SIGNATURE && read(library + dos.e_lfanew, header) &&
          header.Signature == IMAGE_NT_SIGNATURE) {
        const auto &directory = header.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!(directory.VirtualAddress && read(library + directory.VirtualAddress, exports) && exports.Name &&
              read(library + exports.Name, name, sizeof(name) - 1)))
          name[0] = 0;
        if (!name[0] && !(header.FileHeader.Characteristics & IMAGE_FILE_DLL))
          out << "the program";
      }
      for (char &c : name)
        if (c && (c < ' ' || c > '~'))
          c = '?';
      if (name[0])
        out << std::string_view(name);
      else if (library) // a library without exports: where it lies
        out << "@", out.hexadecimal(uint32_t(library >> 32)).hexadecimal(uint32_t(library));
      out << "+";
      out.hexadecimal(uint32_t(address - library));
    }

    // Whether the instruction before this address is a call.
    bool afterCall(uint64_t address) {
      uint8_t code[7];
      if (!read(address - sizeof(code), code))
        return false;
      const auto indirect = [&](size_t size) {
        const uint8_t *at = code + sizeof(code) - size;
        return at[0] == 0xFF && (at[1] >> 3 & 7) == 2;
      };
      return code[2] == 0xE8 || indirect(2) || indirect(3) || indirect(4) || indirect(6) || indirect(7);
    }
  } // namespace

  void Stacks::prepare() {
    m_following = nullptr;
    if (const HMODULE library = GetModuleHandleW(L"ntdll.dll"))
      m_following = reinterpret_cast<void *>(GetProcAddress(library, "NtGetNextThread"));
  }
  void Stacks::begin() {
    end();
    m_part = Part::Ours;
    m_place = 0;
  }
  void Stacks::end() {
    m_part = Part::None;
    if (m_other)
      CloseHandle(m_other);
    m_other = nullptr;
  }

  void Stacks::calls(uint64_t thread, void *handle, Text &out) {
    out << "[Stop] calls of thread " << thread << ": ";
    alignas(16) CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL;
    if (SuspendThread(handle) == DWORD(-1)) {
      out << "it cannot be stopped\n";
      return;
    }
    // No lock may be taken until it runs again.
    const BOOL known = GetThreadContext(handle, &context);
    ResumeThread(handle);
    if (!known) {
      out << "not known\n";
      return;
    }
    Code code;
    if (const uint64_t library = code.of(context.Rip))
      place(context.Rip, library, out);
    else
      out << "outside of any library";
    // Every address on the stack that follows a call. A thread that stands
    // has not changed it since; of one that runs, it is only a guess.
    constexpr size_t part = 512; // entries: a page
    uint32_t found = 0;
    for (size_t first = 0; first < std::size(m_stack) && found < mostCalls; first += part) {
      const uint64_t from = (context.Rsp & ~uint64_t(7)) + first * 8;
      size_t count = part;
      if (!read(from, m_stack, count * 8)) { // the stack ends in here
        count = (4096 - (from & 4095)) / 8;
        if (!read(from, m_stack, count * 8))
          break;
      }
      for (size_t i = 0; i < count && found < mostCalls; ++i) {
        const uint64_t address = m_stack[i];
        if (address < 0x10000 || address >> 47)
          continue;
        const uint64_t library = code.of(address);
        if (!library || !afterCall(address))
          continue;
        out << " < ";
        place(address, library, out);
        ++found;
      }
      if (count < part)
        break;
    }
    out << "\n";
  }

  void Stacks::next(Text &out) {
    const auto relaxed = std::memory_order_relaxed;
    const uint64_t me = threadId();
    if (m_part == Part::Ours) {
      for (; m_place < threadCount; ++m_place) {
        const auto &thread = threads[m_place];
        // What the others wait for is in the report.
        if (thread.state.load(std::memory_order_acquire) != Thread::Live || thread.waits.load(relaxed))
          continue;
        const uint64_t id = thread.id.load(relaxed);
        if (id == me)
          continue;
        const HANDLE handle = OpenThread(access, FALSE, DWORD(id));
        if (!handle)
          continue;
        calls(id, handle, out);
        CloseHandle(handle);
        ++m_place;
        return;
      }
      m_part = Part::AnnounceOthers;
    }
    if (m_part == Part::AnnounceOthers) {
      out << "[Stop] now the calls of the threads that are not in the list above\n";
      m_part = Part::Others;
      return;
    }
    while (m_part == Part::Others) {
      HANDLE following = nullptr;
      if (!m_following ||
          reinterpret_cast<NextThread>(m_following)(GetCurrentProcess(), m_other, access, 0, 0, &following) < 0) {
        out << "[Stop] these were the calls of all threads\n";
        end();
        return;
      }
      if (m_other)
        CloseHandle(m_other);
      m_other = following;
      const uint64_t id = GetThreadId(following);
      bool listed = id == me;
      for (const auto &thread : threads)
        listed |= thread.state.load(std::memory_order_acquire) == Thread::Live && thread.id.load(relaxed) == id;
      if (listed)
        continue;
      calls(id, following, out);
      return;
    }
  }
#else
  void Stacks::prepare() {}
  void Stacks::begin() {}
  void Stacks::end() {}
  void Stacks::calls(uint64_t, void *, Text &) {}
  void Stacks::next(Text &) {}
#endif
} // namespace remix::watch
