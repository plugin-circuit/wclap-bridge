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
// A click of the mouse in the page's empty corner, as the system reports it
void input(PageView &view);
// Runs code in the page as the engine does for a click. Without input() before it, that is a click the page made up.
void run(PageView &view, const std::string &js);
bool finishesWithoutView();                     // a download goes on when its view is closed
bool noticesWithoutWindow();                    // a view in no window tells of files through PageDialogs::notice
bool canShowBoxes();                            // the system's message boxes, which can be seen
std::string closeBox(const std::string &title); // waits for one, closes it as a click would, and returns its text
bool holdKey(PageView &view); // presses a key, and the focus goes before its release. False: nothing done
bool canInput();              // false: input() does nothing
bool kill(PageView &view);    // ends the page's process; false if it can't
bool hasParent(PageView &view, void *parent); // null: none
struct Size {
	int width, height;
	bool operator==(const Size &) const = default;
};
Size sizeOf(PageView &view);
bool isVisible(PageView &view); // apart from its parent

bool isolates();             // whether the web view can isolate our pages
bool tellsFrames();          // whether it tells which frame asks for something
bool hasClipboardToItself(); // false on a system somebody works on

// The rest returns -1 where it can't be tested without a person
// Presses and releases a key in the page: how many of the two events the host got
int unusedKeys(PageView &view, void *parent, char key);
std::string keyOrder();  // which these were, in order: d for a press, u for a release. Empty: nobody knows
std::string whyNoKeys(); // why it can't be tested here
// Only for the page: the engine says there was a key, which the system needn't know of. False: can't be tested
bool pressInPage(PageView &view, void *parent, char key);
std::string whyNoMessage(PageView &view); // for a page that says nothing: what the engine tells of it
int quarantined(const std::string &file); // marked as from the web
int transparent(PageView &view);          // 1 if nothing is drawn where the page draws nothing
int grantsPointerLock(PageView &view);
// Loads two copies of our code: 1 if both work and share no class
int copies(const std::string &library, void *parent);

} // namespace harness
