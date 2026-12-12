#pragma once

// Linux "open file" dialog through SDL (xdg-desktop-portal, zenity fallback),
// used instead of GTK, which Steam Linux Runtime 4 does not ship.

#include <atomic>
#include <filesystem>
#include <string>

#include <SDL3/SDL_dialog.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_timer.h>

#include <rex/logging.h>

namespace skate3 {

// Blocks the calling (main) thread while pumping SDL events. Returns an empty
// path on cancel or when no dialog backend is available.
inline std::filesystem::path ShowOpenFileDialogSDL(const char* title,
                                                   const SDL_DialogFileFilter* filters,
                                                   int filter_count) {
  struct State {
    std::string path;
    std::atomic<bool> done{false};
  } state;
  const SDL_PropertiesID props = SDL_CreateProperties();
  SDL_SetStringProperty(props, SDL_PROP_FILE_DIALOG_TITLE_STRING, title);
  SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_FILTERS_POINTER,
                         const_cast<SDL_DialogFileFilter*>(filters));
  SDL_SetNumberProperty(props, SDL_PROP_FILE_DIALOG_NFILTERS_NUMBER, filter_count);
  SDL_ShowFileDialogWithProperties(
      SDL_FILEDIALOG_OPENFILE,
      [](void* userdata, const char* const* filelist, int) {
        auto* s = static_cast<State*>(userdata);
        if (!filelist) {
          REXLOG_ERROR("File dialog failed: {}", SDL_GetError());
        } else if (filelist[0]) {
          s->path = filelist[0];
        }
        s->done.store(true, std::memory_order_release);
      },
      &state, props);
  // The callback may arrive on another thread; the portal backend needs the
  // main thread to keep pumping events until it does.
  while (!state.done.load(std::memory_order_acquire)) {
    SDL_PumpEvents();
    SDL_Delay(10);
  }
  SDL_DestroyProperties(props);
  return std::filesystem::path(state.path);
}

}  // namespace skate3
