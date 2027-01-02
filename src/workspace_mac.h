#pragma once
#include <string>

namespace henji {

// Queries Photoshop's live main window & inner Cocoa OWL workspace bounds (excluding
// titlebar, Options Bar, left Toolbar, and right Layers/Properties docks) on the macOS
// main thread with zero Accessibility/Screen Recording permissions.
// Returns a JSON event payload {"event":"henjiWorkspace","descriptor":{...}} or empty string.
std::string QueryMacWorkspaceEventJson();

// Schedules a one-at-a-time native macOS alert on the main queue when launching the
// external companion fails. Never throws across the plugin boundary.
void ShowMacLaunchFailedAlert();

}  // namespace henji
