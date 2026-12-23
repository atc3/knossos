#pragma once

/* Each image layer's own brightness/contrast window, kept across sessions.
 *
 * Setting a layer's window in the Layers panel saves it; loading a dataset gives each image
 * layer its saved window, or else the default window from Preferences ▸ Dataset &
 * Segmentation (ViewerState::defaultWindow). A layer is recognised by its data's URL, its
 * dataset's name and its description, so two crops with their own data keep separate
 * windows, while the same layer opened again gets its window back. */

#include "dataset.h"
#include "widgets/intensitywindow.h"

#include <QString>

#include <optional>

namespace intensitywindow {

QString layerKey(const Dataset & layer);
std::optional<Window> savedWindow(const Dataset & layer);
void saveWindow(const Dataset & layer, const Window & window);
void forgetWindow(const Dataset & layer);

}// namespace intensitywindow
