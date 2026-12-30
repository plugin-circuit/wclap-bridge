// The system's part of the web view test. Windows are made but never shown, take no focus, and nothing makes a sound.
#pragma once

#include "page-view.h"

#include <string>

namespace harness {

using wclap_bridge::PageView;

bool start();
void *openParent(int width, int height);
void closeParent(void *parent);
void pump(int milliseconds);
// Runs code in the page as if the user had clicked there
void click(PageView &view, const std::string &js);
bool hasParent(PageView &view, void *parent); // null: none
struct Size {
	int width, height;
	bool operator==(const Size &) const = default;
};
Size sizeOf(PageView &view);
bool isVisible(PageView &view); // apart from its parent

bool isolates(); // whether the web view can isolate our pages

// The rest returns -1 where it can't be tested without a person
// Presses and releases a key in the page: how many of the two events the host got
int unusedKeys(PageView &view, void *parent, char key);
int transparent(PageView &view); // 1 if nothing is drawn where the page draws nothing
int grantsPointerLock(PageView &view);
// Loads two copies of our code: 1 if both work and share no class
int copies(const std::string &library, void *parent);

} // namespace harness
