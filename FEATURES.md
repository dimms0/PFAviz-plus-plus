# PFAviz++ in detail

What each part of PFAviz++ does, with the measurements behind it. For a short overview, see the [README](README.md).

## Feature checklist

One line per feature, in the same order as the details below. Tick the ones to remove. (default) shows whether a feature is on or off by default.

**Loading**

- [ ] Background loading with a progress and statistics popup
- [ ] Memory-mapped, multi-threaded loader
- [ ] LZ4-compressed event storage; notes that can never show are dropped
- [ ] Low peak memory while loading (event stream built a window at a time, compact tick records)
- [ ] Notes paired once, while counting
- [ ] A track that holds most of the file is counted on all threads
- [ ] Compact visual store: LZ4 groups of 2048 notes per key (on)
- [ ] Notes past key 127 dropped as stock PFA drops them; velocities and CC values clamped
- [ ] Weird notes end at their own note-off
- [ ] Exact tempo timing (on)
- [ ] Layered compressed files: notes with no note-off last until the song ends (on)
- [ ] Opens archives and compressed files (7z, zip, xz…), with a picker when an archive holds several MIDIs
- [ ] Deduplicate repeated tracks, plus layered-file piece reading and "assume the rest of a layer repeats" (off)
- [ ] Multi-threaded 7z/xz decompression
- [ ] Tempo events of 0 ignored
- [ ] SMPTE division only for real frame rates
- [ ] Old song freed on its own thread, so closing never freezes the window

**Drawing**

- [ ] Per-key culling to one note per pixel row (no note limit)
- [ ] Merging of edge-to-edge rects of the same colour
- [ ] LOD cache (on)
- [ ] GPU instancing for notes (off, not pixel-exact)
- [ ] Hidden channels get their own drawing data
- [ ] 128 keys by default ("Show all 88 keys" option)
- [ ] Clean drawing, with 3 sub-options under Advanced (on)
- [ ] Tick-based view (off)
- [ ] Wider volume and speed sliders, with exact-value boxes
- [ ] Stretched slider ranges, logarithmic note speed slider
- [ ] Extreme ranges typed into the speed boxes (0.001%–100,000% playback, 0.00006x–1200x note speed)

**Playback**

- [ ] Separate decoder and sender threads on a microsecond clock
- [ ] Output choice: KDMAPI / WinMM; synth kept open across songs
- [ ] Sending limits:
  - [ ] Last-resort skipping while the synth lags (off)
  - [ ] Always skip notes below velocity N
  - [ ] Collapse stacked notes
  - [ ] Limit sending to N messages/s
- [ ] Adaptive multi-threaded decoding ("Decoding threads: up to")
- [ ] Start songs paused after loading (off)
- [ ] Seeking restores the song's state (controllers, programs, bends, GM defaults)

**Statistics**

- [ ] Statistics... window to pick the stats box's lines
  - [ ] Time and frame rate
  - [ ] Notes passed, NPS, polyphony, Max NPS, Max Poly
  - [ ] Synth lines (velocity threshold, voices, CPU)
  - [ ] Advanced lines (sent/skipped/collapsed, pipeline, frame time split) (off)
- [ ] Stats box corner, font, size, background, shadow; "Size as PFA's" (on)
- [ ] Graphs (NPS, polyphony, tempo) with scales, grid lines and a peak marker (Ctrl+G)

**Interface**

- [ ] Windows kept grabbable on screen; places and sizes remembered
- [ ] Scrolling Preferences tabs; main window usable while Preferences is open
- [ ] Preferences in 7 tabs, per-tab Apply and Restore Defaults, Advanced sub-dialogs
- [ ] Hex colour input
- [ ] Track palettes saved by name; then loop / random / unique
- [ ] Loading window with smooth bars and a statistics report (Copy stats; File > Loading Statistics)
  - [ ] Full loading statistics (off)
- [ ] Instant cancel of loading

**Video rendering**

- [ ] Render to MP4 (up to 8192², 1–240 fps; x264, NVENC, AMF, QSV; H.264/HEVC)
- [ ] YUV conversion on the GPU with delayed readback
- [ ] Stats box in the video (optional)
- [ ] Audio from a file (with offset)
- [ ] End time choices, with a fade-out
- [ ] Progress window with a preview; Cancel keeps a playable video

**31-EDO**

- [ ] 31-EDO keyboard layout (256-key mode)
- [ ] 31-EDO tuning via MTS (and pitch-bend tuning, unfinished for MIDI synths)

**Settings and the window**

- [ ] Exact view size typed in
- [ ] config.ini shared by several versions, with config.all.ini
- [ ] `PFAVIZ_*` environment variables for test runs

---

## Details

**Loading**

- Files load on a background thread with a progress and statistics popup: per-stage times, throughput, memory in use and its peak.
- The loader is memory-mapped and multi-threaded. A 100 M-note file loads in about 1.9 s on a 6-core CPU; files that do not fit in memory are read once, at the disk's sequential speed.
- Events are stored LZ4-compressed (liblz4's HC: 0.2–0.4 bytes per event on black MIDIs), and notes that can never show are dropped: a 1.1 billion-note, 6.3 GB file takes about 270 MB once loaded.
- Peak memory while loading stays close to what the song takes once loaded. The event stream is built a window at a time, and the count pass works out where every note ends, so pairing finishes each note at once instead of holding back every later note of its key until its note-off. _Night of Nights_ (17.7 GB, 2.3 billion notes): peak 10.4 → 4.4 GB, 3.9 GB once loaded; _Destruction 321 SE_: 2.7 → 1.5 GB. The notes' ticks are kept as compact records per track and merged a window at a time, so songs with billions of distinct ticks fit too: _nut3_ (1 billion ticks) peaks at 3.5 GB instead of 21.5 GB.
- **Notes are paired once, while counting** (2026-11-15). The count pass already applied the original's pairing rules track by track; now every note's end comes from there in a compact channel (0.01–0.4 bytes a note), and the pairing stage only sorts the notes into place. On 14 large black MIDIs (0.36–2.0 GB) every one loads faster (by 4–51 %) and peaks lower, most where notes are held long: _Dead Zone Logizomechanophobia Mode_ (267 M notes) loads in 4.5 s instead of 9.2 s, peaking at 0.4 GB instead of 4.3 GB; Paprika's _Aua Ah_ merge in 4.5 s instead of 6.7 s, peaking at 0.6 GB instead of 1.5 GB; a 451-track Paprika edit peaks at 0.35 GB instead of 0.84 GB. Files of many short tracks gain least: the count pass does more work.
- **A track that holds most of the file is counted on all threads**: a quick pass cuts it at event boundaries, the pieces are counted at once and joined in order. _Window_ (one 1.37 GB track) counts in about 3 s instead of 5.6 s, and loads in 4.7 s instead of 7.7 s.
- **Compact visual store** (Performance tab, on by default) keeps the notes LZ4-compressed in groups of 2048 per key, decoding only the groups a frame draws: 20–36 % less memory for the notes (_Night of Nights_: 2,260 → 1,635 MB), with the same pixels. Frames read from it while scrubbing (a jump every frame) cost 0–25 % more CPU, still under about 6 ms on _Night of Nights_ and _Destruction 321 SE_.
- Notes transposed past key 127 (a common black MIDI artefact) are read as stock Piano From Above reads them and dropped, instead of throwing the rest of their track out of step; velocities and controller values past 127 are clamped.
- **Weird notes end at their own note-off** (always: the option to end them at their first note-off is gone). When more than 10 notes stack up on one channel and key in a track, the original pairs the next note-off with the latest unpaired note of that key on _any_ channel; a note taken from another channel's stack is then paired again by its own channel's note-off. The original draws it to that later note-off but stops drawing it (and unlights its key) at the first one, so it seems to end early, often the moment it reaches the keyboard. Here it lasts to its later note-off, which in _Night of Nights_ is its own channel's for 1,146 of its 1,174 such notes (a note-off on another channel cannot end it). Songs with them also load with one pairing pass instead of two (_Night of Nights_, from an SSD: loading 76 s, pairing 53 s).
- **Exact tempo timing** (Misc tab, on by default; for songs opened next): each tick's time is the exact sum of the tempo segments before it, rounded down once. The original rounds each tempo segment down to whole microseconds on its own, so a segment shorter than a microsecond takes no time: a song counting up its tempo every 7 ticks at a division of 8 collapses into an instant once the tempo reaches 1 µs a beat (60 million BPM), and runs at half speed at 2 µs (30 million BPM). Off, times are the original's to the microsecond (it differs by under a microsecond per tempo change, which can add up on songs with many of them).
- **Layered compressed files: notes without a note-off last until the song's end** (Misc tab, on by default). Layered black MIDIs (a MIDI compressed in two or more layers, such as `.mid.xz.xz`) often leave the note-offs out to fit more notes, and expect the player to end them at the end of the file. Other songs are drawn as the original draws them, which never draws such notes.
- Archives and compressed files open the MIDI file inside; an archive holding several asks which one to open, with their sizes.
- **Deduplicate repeated tracks** (Performance tab, off by default): identical tracks are loaded once and drawn and counted as many times as they appear, in plain files and archives alike. Layered compressed files (a MIDI cut into pieces, each compressed, repeated and compressed again, several layers deep, so that a few MB expand to terabytes) are read as their distinct pieces, so files of trillions of notes load in a minute or two: _NoiseMidi_ (94 trillion notes) in about 2 minutes. "Assume the rest of a layer repeats when its size fits" (on by default) skips decoding the rest of a layer once its pattern repeats; it is exact unless a different piece happens to have the same size. Duplicates are played once, which can sound quieter on a synth that stacks identical notes.
- 7z (LZMA2) and xz files compressed on several threads decompress on the loading threads (Performance tab), instead of on one.
- Tempo events of 0 (damaged files) are ignored instead of stopping time.
- A file's time division is read as SMPTE only for real frame rates (24, 25, 29.97 and 30 fps), so files with a very fine PPQN (such as 61440) are no longer squeezed to time 0.
- Closing or switching songs no longer freezes the window, however large the song: the old one is freed on a thread of its own.

**Drawing**

- Each frame finds, per key, only the notes that own a pixel row, so drawing cost depends on the window size, not the note count. There is no note limit.
- Consecutive one-colour rects of a key that meet edge to edge are drawn as one, with the same pixels. In dense passages, where every pixel row has its own note, this removes almost all of them (the end of _rftmis_: 69,400 rects per frame → 373, frame time 1.55 → 0.87 ms).
- An optional **LOD cache** (on by default) keeps, for the current window size and note speed, only the notes that can show, built in the background around the playhead. Dense songs draw several times faster with the same pixels.
- Optional **GPU instancing for notes** (Performance tab, off by default): each note goes to the GPU as one 32-byte instance instead of two quads (160 bytes), and a vertex shader builds its rects. It is not pixel-exact: over the test harness's 90,000 frames, 171 differ from the original, each by one colour level (out of 255) along one or two pixel columns of a note's gradient; note edges are never off. With a long note span it saves about a quarter of the frame time (rftmis at 3 s: 0.49 → 0.36 ms median); at short spans it is about even.
- **Hidden channels** get their own drawing data, built in the background ("Applying hidden channels..." until ready), so hiding most of a black MIDI's tracks makes it faster.
- **128 keys** by default ("Show all 88 keys" is still there).
- **Clean drawing** (Notes & keys > Note drawing, on by default): leaves out three rounding quirks of the original's note drawing. Each can be turned off on its own under Advanced: every note at least one pixel tall; short notes kept on screen from the top edge until they reach the keyboard (the original can drop such notes at either end); and note edges rounded evenly, so lower layers never show past notes above. With some of them off, the switch shows partly checked.
- **Tick-based view** (Misc tab, off by default): notes are spaced by their ticks instead of their time, a quarter note always as tall as half a second at 120 BPM, so a tempo change no longer stretches or squeezes the notes; the playhead moves through each beat at the song's own pace. Measure lines follow the same spacing, and key fades and the hit line keep real time.
- The volume, playback speed and note speed sliders are wider than the original's, and the playback and note speed sliders are each followed by a box with the exact value (always shown).
- The toolbar's sliders are wider than the original's, and the speed sliders' ranges are stretched with them, so a pixel moves each as far as before: playback speed from 5% to 269% with 100% in the middle (as the original's), its right half moving as the original did and its left half going down to 5%. The **note speed slider** is logarithmic, 0.06 (the default) in the middle, about 535 at the left and 0.00072 at the right (0.0001x to 83x in the box beside it). The boxes beside the speed sliders are wide enough for the longest value either slider gives.
- The boxes beside the playback and note speed sliders take far more than the sliders (their tips say so): playback speed from 0.001% to 100,000%, note speed from 0.00006x to 1,200x (a third of the view spanning 0.05 ms to 1000 s); the keys' speed steps reach the same limits. The sliders stay at their ends beyond their ranges. Played with rendered audio on 9KX2 at each end and both together (1000x with the whole song in view, 0.00001x with the shortest view), it kept its frame rate and nothing broke.

**Playback**

- Audio runs on its own decoder and sender threads, off a microsecond clock, independent of the frame rate. The output is chosen in Preferences > Audio, a subtab each: **KDMAPI** (OmniMIDI and other synths that provide it; WinMM's device when none is installed) or **WinMM** (a MIDI output device for each of the 16 MIDI ports, with Refresh devices to list them again). or **Maestro** (maestro.dll: its own engine with a port for each MIDI port, up to Max number of ports created, 1-16, or with Automatically adjust ports the song's highest port + 1 up to that max; a port past them is not played. Events are sent 50 ms ahead with timestamps, so the sender never spins, and with Remove latency from events they are scheduled the engine's latency early so they are heard at their times; long sends as KDMAPI's, one per port and batch; a button opens Maestro's settings for PFAviz++. A pause, mute or seek drops what Maestro has scheduled and sends the controllers again). Choosing a subtab, or a device, switches to it at once, without Apply. The synth is opened once and stays open across songs, so it loads its soundfonts only at the first song (or when the output setting changes); a song that closes leaves its channels reset.
- **MIDI ports**: a track's port events (meta FF 21) put its events from that tick on onto that port (before the first, and in a track without one: port 0). On WinMM each port plays on its own device, each device sending from a thread of its own; a port with no device, or past 15, is not played. KDMAPI plays every port's events together, as before. Stack collapsing, skipping and the seek chase keep each port's channels apart.
- Every event is sent by default. Optional limits (Performance > Sending), for synths that fall behind:
  - **Last-resort skipping while the synth lags** (off by default): once the synth lags over 100 ms behind, quiet note-ons go first, rising to every note-on at 400 ms.
  - **Always skip notes quieter than velocity N** (default 20), with their note-offs.
  - **Collapse stacked notes**: one voice per channel, key and tick, lasting until the last of the stacked notes ends. RFTMIS rev10 sends 42 % fewer note-ons.
  - **Limit sending to N messages/s**: looks 50 ms ahead and skips the quietest note-ons first so the rest fit; within the last velocity it thins evenly, so songs with one velocity still play partly. Note-ons stay within N/2 per second; total messages average N but can briefly reach about 1.5 N as earlier notes end.
- When one thread cannot decode a dense passage in time, decoding spreads over more threads, up to Performance > Playback's "Decoding threads: up to" (0: auto, half the logical processors; a change applies at once), and back to one when the passage ends. The visuals stay exact; audio may differ slightly from one thread's: with collapsing on, a tick split between threads can sound a key once per thread, and the send budget is shared between them. Night of Nights' busiest second (224 M events) decodes in 0.18 s on 16 threads with collapsing, the budget and the velocity floor on, against 0.96 s on one.
- **Start songs paused after loading** (Performance > Playback, off by default).
- Mute, volume, pause, stop and seeking behave as in the original. The metronome and the number-key channel muting and hiding are gone.
- Seeking restores the song's state at the new position, wherever you came from:
  - It resets all controllers, then sends each channel's last value before that point of every controller, program, pitch bend and channel pressure, in the order the song set them, so bank selects still come before their program changes.
  - Volume and pan go back to the GM defaults (100 and 64) on channels with no value yet. So do bank, program, reverb and chorus on channels that only set them later in the song.
  - It looks back only until every value it needs is found, which usually takes microseconds.

**Statistics**

- Each line of the stats box is chosen in Stats > **Statistics...** (a window that can be made larger); with every line off the box is not drawn. The lines:
  - Time and frame rate (on by default: time). The original's "Score: N/A" line is gone.
  - Notes passed, NPS (note-ons in the last second) and polyphony (note-ons minus the note-offs that release a held note of the same track, channel and key), from 1 ms tables built at load time (on by default; not counted while they are all off). Max NPS and Max Poly, under them by default, are the most of each in any millisecond of the song up to the point played (a peak inside one millisecond doesn't show, as the polyphony line can't show it either).
  - Synth: the velocity skip threshold, and the synth's voices and CPU (KDMAPI, or Maestro's voice count and render load).
  - With Stats > **Advanced lines** on (off by default; a config that showed any of them turns it on), the lines for troubleshooting playback: messages sent (handed to the output), skipped and collapsed per second and the sender's lag; the playback pipeline, to see what holds playback back (messages decoded per second, how busy the decoder, with "×N" while N threads decode, and sender threads are, how full the ring between them is, average and peak, and the output's cost per message: a busy decoder with an empty ring is the decoder's limit; a full ring with a busy sender is the output's, and a rising send cost means the synth is pushing back); and the frame time, split into logic, notes, the rest of the scene and Present. Off, they are neither listed nor drawn. The window's details (which lines need a song reopened, playback or KDMAPI) are in its list's hover tip.
- The box's corner, font, size (width × height in pixels, or as at 1080p growing with the window's height), translucent background and text shadow are set in Stats; the shadow follows the corner (to the left in the left corners, up in the bottom ones). The height's box always shows the height the box is drawn at, also when the font's size or "Size as PFA's" sets it. "Size as PFA's" (on by default) keeps the original's size: 156 pixels wide, unscaled, and 16 pixels a line plus 6, so the box grows and shrinks as lines are shown or hidden, as the original's does. Otherwise its height shared by its lines sets the font size, or the font size can be set instead (the height then follows it, so the text is the same size whatever lines are shown); either way the width is the least it takes, and the box widens itself so the text never overlaps. Settings from before keep the size they had.
- **Graphs** (View > Graphs, Ctrl+G; set in Stats > Graphs...): notes per second, polyphony and tempo over the last moments (a millisecond to ten minutes, the time now at the right edge), each in its own box. Each is filled or a line, in its own colour, with its text at the left or the right, in the order you choose from top to bottom. Each scale follows the highest value shown, easing up and down at speeds you set, and its bottom sits at zero or at the lowest value shown. The size set is each graph's plot; its text goes above and its scale beside it, so the box widens and narrows with the scale's values while the plot keeps its size. A vertical scale can show round values beside the plot with faint lines across, on the side away from the boxes' corner (in a left corner, at the right), so the plot never moves as the values' width changes. A bright line (in a colour you choose) can mark the highest value shown, with that value written by it; it rises at once but comes down only once the highest value has stayed under it for a second of song time, so a song whose bursts come and go as the window slides no longer makes it flick between values.

**Interface**

- No window opens where its title bar can't be grabbed: the main window, Preferences and every dialog are checked as they open. A title bar not wholly on a screen from top to bottom, or with less than half its width (or 200 pixels) on screen, is moved onto the nearest screen, the whole window with it where it fits. Once open, a window can be dragged anywhere, off the screens too; the main window's position is saved as it would open, so it always comes back on screen. Preferences and the other dialogs (loading, Statistics, Graphs and the rest) open where they were last, and the resizable ones (the loading window and its statistics, Statistics, the video progress window, choosing a MIDI in an archive) at the size they were last given by hand. Places are kept by title as the windows are moved, resized, hidden or closed, saved to the settings within two seconds (so they hold across a crash too), and put back on screen if that is no longer on one; the loading window and the statistics it turns into keep a place each. A main window saved at (100, -300) opens at (100, 0); one dragged to (-900, -450) stays there and is saved at (0, 0).
- Preferences fit the screen: a tab that does not fit (a large display scaling, a small screen) scrolls, so OK and Apply stay in reach. The main window stays usable while Preferences is open.
- **Preferences** are in seven tabs by task: Notes & keys (the keys shown, track colours, note drawing), Stats, Audio (subtabs KDMAPI and WinMM, which switch the output as they are chosen), Interface, Performance (loading, drawing, memory, sending and decoding), Video rendering and Misc (the background and bar colours, the background image, 31-EDO, the loading statistics, timing and pairing). The layouts run down the page, at most two settings to a line, and choices between options are listed one under another. Each tab sets only what it shows, Apply lights only while a tab differs from what it last applied (a change undone, or a dialog closed with nothing changed, leaves it off; a colour picked lights it as any other change does), and each tab has Restore Defaults in the same corner (Audio's keeps the output). Rarer settings open in their own dialogs (such as Clean drawing's Advanced...), short labels carry the details in hover tips, and a value a tab cannot take brings that tab to the front.
- Colours of the background, the bar above the keys and the tracks are set in Preferences > Misc (the background and the bar) and Notes & keys (the tracks); the colour dialog takes hex codes (`#RRGGBB` or `#RGB`), as do colour settings in the config file. A changed track palette recolours the open song at once. Track palettes can be saved under a name and picked again. After the palette's colours, channels take them again (_then loop_), random ones as the original does (_then random_), or random ones that never repeat (_then unique_): each differs from every other and from the palette's, drawn from the original's range of bright colours while it has some left, then from all 16.7 million.
- The loading window shows each stage's progress and time (its bars glide to each new value instead of jumping a few times a second), and, when the load is done (Misc > "Show loading statistics after a file is loaded", off by default), a report: the load time, notes, speed and peak memory up top, then each stage's time and the song's tracks, events and notes. Misc > "Show the full loading statistics" (off by default) adds the counting's details while it loads, and to the report each stage's parts, the song's contents, its memory by part, the process's memory and how the file was read, in two columns (one when the window is narrower; narrower than that, it keeps its width and scrolls sideways). Copy stats copies it as text. The last load's report opens again from File > Loading Statistics, whether or not it showed by itself.
- Cancel closes the loading window at once, at any stage. The load stops in the background and frees its memory; a song opened meanwhile waits for that, then loads.

**Video rendering** (File > Render Song..., or Preferences > Video rendering > Start rendering for the open song: the same settings, kept in both)

- Renders the open song from start to end to an MP4, off-screen at any resolution up to 8192 × 8192 and 1–240 fps, with x264 (CPU) or a hardware encoder (NVIDIA NVENC, AMD AMF or Intel QSV; H.264 or HEVC), a quality setting (CRF, CQ or QP; default 20) and a speed preset.
- Frames are converted to YUV 4:2:0 (BT.709) on the GPU and read back a few frames behind the GPU, so ffmpeg only encodes. At 1080p60 on an RTX 3060: about 290 fps with x264 veryfast, 540 fps with NVENC.
- A frame is what the window shows (keyboard and notes with the current view, note speed, colours and hidden channels) plus, optionally, the stats box (its chosen lines, less the synth and frame-time ones).
- Audio, optionally: an audio file, starting at the song's 0 s mark (the MIDI's start, where a render of it starts, so notes that make no sound at the start cannot throw it off), then moved by an offset from -60 to +60 seconds, moved by "Audio offset" (its range in its hover tip).
- **End**: the video ends a set time after the song's last event (0 to 60 s, 0.5 s by default as before), its audio fading out over the last of it (a second at most) instead of stopping dead; or when its audio ends, but never before the last event: the audio file's own length (with its offset). Without audio it ends as the first choice says. On a test MIDI (a pedalled chord ending at 1 s, with 3 s of lead-in) the videos came out 6.0 s with a 1 s fade (2 s after) and 9.0 s (a 6 s audio file).
- Needs `ffmpeg.exe` in the current folder, next to `PFAviz++.exe`, or on the PATH. The progress window looks like the loading window: the output's name and folder, what it is doing, a preview of the latest frame (taking the room the window is given), the time elapsed, the video's frames a second and speed against real time, the audio's speed and the time left (each part's figures stop where they ended once it is done), smooth bars for the video, the audio, putting the audio into the video (ffmpeg's progress) and all of it together, and the song time, frame size, encoder and the audio engine's speed. Cancel keeps a playable video of the part done so far.

**31-EDO** (Preferences > Misc > 31-EDO; the layout: Notes & keys)

- **31-EDO keyboard layout (256 key mode only)**: the 256-key view laid out as a 31-EDO keyboard, 31 keys an octave, with the half sharps and flats as their own tiers of keys.
- 31-EDO tuning retunes the synth (by MIDI Tuning Standard messages) so keys past 127 play, each at its 31-EDO pitch; it applies at once. Off, keys past 127 are not played. A pitch-bend tuning, for synths without MTS, is there too but does not work yet with MIDI synths; with Pre-Render both work (see Pre-Render).

**Settings and the window**

- The notes and keyboard area's exact size can be typed in under Interface > View size, up to its monitor's size less the visible title, frame, menu and controls bars (which are added around it; Windows' invisible resize borders don't count). The window then moves, if it has to, so its visible frame lies wholly on that monitor. The size the page shows is always accepted as it is, even maximized or in full screen.
- Settings are kept in `%APPDATA%\PFAviz++\config.ini`. Several versions can share it, even running at once: each saves only the settings it changed and keeps the ones it does not know, and every setting is also kept in `config.all.ini` beside it, so one an older version dropped comes back with the next newer one.
- Environment variables for timed test runs: `PFAVIZ_MUTE=1`, `PFAVIZ_UNCAPPED=1`, `PFAVIZ_NOTESPEED=x`, `PFAVIZ_MAXIMIZE=1`, `PFAVIZ_FRAMELOG=file` (frame times every half second), `PFAVIZ_GDITEXT=1` (the GDI text fallback even with D3DX installed), `PFAVIZ_START=seconds` (starts that far into the song), `PFAVIZ_SPEED=x` (plays at x times), `PFAVIZ_EXIT_AFTER=seconds` (closes the window without saving the configuration) and `PFAVIZ_RENDER=out.mp4` (renders the song with the saved video settings, then closes; with `PFAVIZ_ENCODER=n`, the n-th encoder of the list instead, `PFAVIZ_CAPTUREDEPTH=n` frames in flight, `PFAVIZ_BGRXPIPE=1` BGRX frames converted by ffmpeg).
