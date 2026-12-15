// Keeps LINE's helper processes supplied with the bridge: the call process
// (Data\plugin\LineCall\<version>\LineCall.exe) and the photo / video viewer
// (Data\plugin\LineMediaPlayer\<version>\LineMediaPlayer.exe).
//
// LINE 26.7 checks those folders against a signed manifest (.manifest\manifest.json) before it starts
// a helper and installs the helper again into a new folder (<version>_<n>) when the folder holds
// anything else, such as platformthemes\line_a11y.dll (seen 2026-12-15): photos and videos then did
// not open ("downloading the viewer plugin", sometimes "could not download the plugin"). So the bridge
// stays out of those folders. The bridge in LINE.exe keeps a copy of itself in
// %LOCALAPPDATA%\LineMR\helper-plugins\platformthemes and points QT_PLUGIN_PATH there; the helpers
// LINE starts inherit LINE's environment and their Qt loads the bridge from there. Copies earlier
// builds put into the helpers' folders are removed. At start-up and every 30 s.

#pragma once

class QObject;

namespace line_a11y {

// Starts the copying (LINE.exe only); `parent` owns the timer.
void startCallBridgeSync(QObject *parent);

} // namespace line_a11y
