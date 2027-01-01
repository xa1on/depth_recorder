#pragma once
#include "frame_inbox.h"
#include "ui_win32.h"
#include <cstdint>
#include <string>

namespace dr {

void ring_consumer_loop(RecorderAppState& app, FrameInbox& inbox);
void writer_loop(RecorderAppState& app, FrameInbox& inbox, uint64_t max_frames);
void finish_recording(RecorderAppState& app, FrameInbox& inbox, bool success,
                      std::wstring message, std::wstring folder = {});
void autopack_loop(RecorderAppState& app);
void enqueue_autopack(RecorderAppState& app, const std::wstring& clip_folder);
void cancel_autopack(RecorderAppState& app);
void stop_autopack(RecorderAppState& app);

} // namespace dr
