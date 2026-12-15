# Test plan: opening and saving what a message holds

Every release must pass these checks before it is tagged. They cover what users do most with a
message: read a long text in full, open or download a photo, play a voice message or video, open
or download a file (Word, PDF, Excel, ...) and open a link. Each has to work with the keyboard
alone, in the same way a mouse click works.

`tests/verify_message_content.py` runs the Enter checks (and, with `--save`, the Ctrl+S checks)
against the running LINE. The checks marked **manual** need a person with NVDA.

## Test setup

| | |
|---|---|
| LINE | The current Microsoft Store version (write the version down: `LINE.exe` file version). Repeat after every LINE update. |
| Bridge / add-on | The build under test: `tools\install-bridge.ps1 -Restart`, `tools\dev-install-addon.ps1`. |
| NVDA | The current release; NVDA 2025.x (32-bit) once per release (finding 84). |
| Languages | Thai first; English, Japanese, Simplified and Traditional Chinese for the long-message and file checks (LINE's words differ: "See more" is ดูเพิ่มเติม / See more / もっと見る / 显示更多 / 顯示更多). Change LINE's language in its settings (or `language=` in `LINE\Data\LINE.ini` while LINE is closed). |
| Chats | Keep Memo (own messages) **and** a group (received messages: LINE draws the sender's name and picture there) **and** a one-to-one chat. |

### Test messages

Put these into Keep Memo (and have a second account send the same into a group and a one-to-one chat):

| Kind | Message |
|---|---|
| Long text | A text over about 1,000 characters (LINE cuts it and shows "See more"), one with paragraphs, one with a link inside |
| Photo | One photo; an album (4 or more photos sent together) |
| Video | A video of 10 s or more |
| Voice message | A voice message of 5-40 s |
| Files | `.docx`, `.doc`, `.pdf`, `.xlsx`, `.pptx`, `.txt`, `.zip`, and a file type LINE has no icon for (e.g. `.csv`); one with a long name that wraps over two lines |
| Links | One address alone; an address with a preview card; two addresses in one message; a YouTube address; an address so long that LINE wraps it |

Files expire on LINE's server after about 7 days: send fresh ones before a test run.

## Requirements and checks

Move the reading cursor to the message with the arrow keys (NVDA reads the message), then:

### 1. Long messages

| # | Check | Expected | How |
|---|---|---|---|
| 1.1 | Enter or Space on a long message (own, received in a group, received one-to-one) | LINE's "See more" window opens and NVDA is in a text field that reads the whole message line by line | auto (`long`) + manual |
| 1.2 | Up/Down, Control+Up/Down, Home/End in that window | lines, paragraphs, line start/end; "line feed" only at the writer's line breaks | manual |
| 1.3 | Escape | the window closes, NVDA is back on the same message | auto + manual |
| 1.4 | A long message with a link: Enter | the full text opens first (not the link); Enter on the link's line in the full text opens the link | manual |
| 1.5 | All five LINE languages | 1.1 works in each | auto (`--kinds long`, LINE switched) |
| 1.6 | A message that is not cut (no "See more") | Enter opens its link if it has one, else nothing happens and nothing else opens | auto (reported as "not judged") |

### 2. Photos

| # | Check | Expected | How |
|---|---|---|---|
| 2.1 | Enter on a photo / album message | LINE's viewer opens on that photo | auto (`photo`) |
| 2.2 | Escape in the viewer | the viewer closes, NVDA is back on the message | auto + manual |
| 2.3 | Ctrl+S on a photo message | LINE's Save As dialog opens; saving writes the photo | auto (`--save`) + manual save |
| 2.4 | Applications key on a photo message | LINE's menu with "Save as..." / "Share" ...; NVDA reads the first item | manual |
| 2.5 | Chat menu > Photos & videos: arrows, Enter, Applications > Save | moves by photo, opens the viewer, Save opens the folder choice | manual |

### 3. Voice messages and videos

| # | Check | Expected | How |
|---|---|---|---|
| 3.1 | Enter on a voice message | it plays; Enter again pauses | auto (`voice`: play button clicked) + manual (heard) |
| 3.2 | Enter on a video message | LINE's viewer opens and plays the video | auto (`video`) |
| 3.3 | In the viewer: Space, Left/Right, Page Up/Down, Escape | play/pause, seek 5 s / 30 s, close back to the message | manual |
| 3.4 | Ctrl+S on a voice message / video | Save As opens; the saved file plays in another player | auto (`--save`) + manual |
| 3.5 | Alt+Shift+T on a voice message (transcription on) | the text appears in the transcription window | manual |

### 4. Files (Word, PDF and other documents)

| # | Check | Expected | How |
|---|---|---|---|
| 4.1 | Enter on a `.docx`, `.doc`, `.pdf`, `.xlsx`, ... message, own and received (group and one-to-one) | LINE downloads the file (into its download folder, Downloads by default) and Windows opens it in its program (Word, Acrobat, Excel ...) | auto (`file`) |
| 4.2 | The same file again after its downloaded copy was moved or deleted (move it out of Downloads first) | one Enter downloads it again and opens it; bridge.log "LINE found its downloaded copy gone; clicking again" | manual (move the file), result auto (`file`) |
| 4.3 | Ctrl+S on a file message | LINE's Save As opens with the file's name; saving writes the file | auto (`--save`) + manual save |
| 4.4 | Applications key on a file message | LINE's menu with "Save as..."; choosing it opens Save As | manual |
| 4.5 | An expired file ("หมดเวลาเก็บไฟล์" / "Expired") | NVDA reads that it expired; Enter does not pretend to open it | manual |
| 4.6 | A file type without its own icon and a file with a two-line name | 4.1 and 4.3 work | manual |
| 4.7 | Chat menu > Files: arrows, Enter, Applications > Save | moves by file, opens it, Save opens Save As | manual |

### 5. Links

| # | Check | Expected | How |
|---|---|---|---|
| 5.1 | Enter on a message with one address | the default browser opens exactly that address (also when LINE wrapped it) | auto (`link`) + check the address |
| 5.2 | Enter on a message with two or more addresses | a menu "Choose a link to open" lists them; 1-9 or Enter opens the chosen one | auto + manual |
| 5.3 | Enter on a link preview card | the address opens | auto |
| 5.4 | Alt+Shift+Y on a YouTube address | the YouTube download dialog opens | manual |
| 5.5 | Chat menu > Links: Enter, Applications > Copy link | opens the address; copies the whole address | manual |

### 6. LINE's helper programs (viewer, calls)

LINE 26.7 checks the folders of its photo / video viewer (`LineMediaPlayer`) and call program (`LineCall`) against a manifest and installs them again when a folder holds any other file. The bridge must never be put there.

| # | Check | Expected | How |
|---|---|---|---|
| 6.1 | Open 3 photos / videos one after the other | each opens at once; no "Downloading the photo viewer plugin" / "Could not download the plugin" window | auto (`photo`, `video`) |
| 6.2 | `%LOCALAPPDATA%\LINE\Data\plugin\*\<version>` after the run | no `platformthemes` folder; no new `<version>_<n>` folder appeared during the run | auto (`helper` line) |
| 6.3 | `logs\linemediaplayer.log` / `logs\linecall.log` | "line_a11y loaded into ... LineMediaPlayer.exe" for the viewers LINE started after LINE itself (the bridge comes from `%LOCALAPPDATA%\LineMR\helper-plugins`) | manual (read the log) |
| 6.4 | NVDA in the viewer (Escape, video keys) and in an incoming call | NVDA reads the viewer and the call window as before | manual |

## Running the automatic checks

```powershell
# LINE logged in, the chat to test open (Keep Memo first, then a group):
python tests\verify_message_content.py --chat "Keep Memo"
python tests\verify_message_content.py --kinds long,file --max 5
# With LINE in front (real keys; nothing else must take the keyboard meanwhile):
python tests\verify_message_content.py --save
```

The script picks up to `--max` messages of each kind (newest first), presses Enter on each through
the bridge and closes what opened (only the window that opened: the viewer, the full-text window,
the file's own window). A browser tab opened by a link check stays open. Exit code 1 if any check
failed; "not judged" lines need a look (for example a tall message without "See more").

Keep the output with the release notes of the test run: LINE version, language, chat kind, result.
