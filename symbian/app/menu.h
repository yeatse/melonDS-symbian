// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
class RFs;
namespace belle {
class Display;
enum class Choice { Resume, Library, Exit };
// The menu over a paused game
Choice Menu(RFs &fs, Display &display);
// A page with one message, until a tap
bool Message(Display &display, const char *title, const char *text);
// Shows a line of text once and goes on.
void Notice(Display &display, const char *text);
} // namespace belle
