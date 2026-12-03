/*
    Copyright 2026 AnyCloud

    Licensed under the Apache License, Version 2.0 (the "License");
    you may not use this file except in compliance with the License.
    You may obtain a copy of the License at

        http://www.apache.org/licenses/LICENSE-2.0

    Unless required by applicable law or agreed to in writing, software
    distributed under the License is distributed on an "AS IS" BASIS,
    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
    See the License for the specific language governing permissions and
    limitations under the License.
*/

#pragma once

#include <algorithm>
#include <mutex>

#include <borealis/core/input.hpp>

namespace brls
{

/// Virtual gamepad used to inject button presses from other threads (the LAN
/// share turns http requests into controller input). A press is held for a
/// number of frames so the main loop is guaranteed to see it, and several
/// presses of the same button are merged instead of queued.
class VirtualPad
{
  public:
    /// Holds `button` down for `frames` frames (clamped to 1..30). Thread safe,
    /// can be called from any thread.
    static void press(ControllerButton button, int frames = 3)
    {
        if (button < 0 || button >= _BUTTON_MAX)
            return;

        frames = std::clamp(frames, 1, 30);

        std::lock_guard<std::mutex> lock(mutex);
        counters[button] = std::max(counters[button], frames);
    }

    /// Applies the pending presses to this frame's controller state and
    /// consumes one frame from every counter. Called from the main loop only.
    static void apply(ControllerState* state)
    {
        if (!state)
            return;

        std::lock_guard<std::mutex> lock(mutex);
        for (int i = 0; i < _BUTTON_MAX; i++)
        {
            if (counters[i] <= 0)
                continue;

            state->buttons[i] = true;

            // Focus navigation only looks at the BUTTON_NAV_* mirrors, which
            // each platform fills from its own pad state before this hook
            // runs, so they have to be mirrored by hand.
            switch (i)
            {
                case BUTTON_UP: state->buttons[BUTTON_NAV_UP] = true; break;
                case BUTTON_DOWN: state->buttons[BUTTON_NAV_DOWN] = true; break;
                case BUTTON_LEFT: state->buttons[BUTTON_NAV_LEFT] = true; break;
                case BUTTON_RIGHT: state->buttons[BUTTON_NAV_RIGHT] = true; break;
                default: break;
            }

            counters[i]--;
        }
    }

  private:
    inline static std::mutex mutex;
    inline static int counters[_BUTTON_MAX] = {};
};

} // namespace brls
