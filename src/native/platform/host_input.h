#pragma once
#include <atomic>
#include <cstdint>

namespace remix {
  // The keyboard and mouse of a window the host made (Windows), between SDL's
  // window procedure and the host's: SDL runs first, so the UI keeps its input
  // while the host's part is held back. Only messages can be held: a game that
  // reads DirectInput, GetAsyncKeyState or GetRawInputBuffer still sees all.
  class HostInput {
  public:
    HostInput() = default;
    ~HostInput() { detach(); }
    HostInput(const HostInput &) = delete;
    HostInput &operator=(const HostInput &) = delete;

    // Before SDL wraps the window, and after it let go of it. False: the
    // window belongs to another process.
    bool attach(void *window);
    void detach();
    bool attached() const { return m_window != nullptr; }

    // Withholds new key presses, text, mouse movement, clicks and the wheel
    // from the host. Releases still reach it, so nothing stays pressed.
    void holdMessages(bool hold) { m_holdsMessages = hold; }
    // Once per UI frame: hides the cursor, keeps it in place, and returns how
    // far the mouse moved since the last call. Without hold, all of that ends.
    void holdMouse(bool hold, float &x, float &y);

    // The host window's messages (its thread). True: result is the answer and
    // the host does not get the message.
    bool filter(void *window, uint32_t message, uintptr_t word, intptr_t data, intptr_t &result);

  private:
    void registerRawMouse();
    void unregisterRawMouse();

    void *m_window = nullptr;
    std::atomic<bool> m_holdsMessages = false, m_holdsMouse = false;
    std::atomic<int32_t> m_rawX = 0, m_rawY = 0;
    // Movement comes from raw input, else from the cursor.
    bool m_usesRaw = false, m_registeredRaw = false;
    int32_t m_cursorX = 0, m_cursorY = 0;
  };
} // namespace remix
