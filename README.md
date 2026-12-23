# NYMR Owl Manager

A Windows desktop program for managing the NYMR Meeting Owls through the Owl Labs Nest.

## What it does

**1. Sign in.** The app opens the real Owl Labs Nest sign-in page inside its window. You sign
in exactly as you would in your browser: password, MFA code, Google or SSO. Your password goes
straight to Owl Labs. The app never sees it and never stores it.

**2. Owl Manager screen.** As soon as the Nest has signed you in, the app switches to its own
screen, styled like the Nest Devices page. Its purple bar is the window's title bar: drag it to
move the window, double-click it to maximise, and use the minimise, maximise and close buttons on
the right.

- A table of every Owl: name, online/offline, type, serial number, software version, location
  and IP address. **Offline Owls have a red status** and **Owls with an update waiting have an
  orange "!"** next to their version. Problems are listed first.
- Summary badges, for example `3 online  2 offline  1 update waiting  Needs attention`. Click
  the online, offline or update badge to see just those Owls; click it again for all of them.
- **Search** (Ctrl+F) filters the table. Typing `update` shows the Owls with an update waiting.
- **Sorting:** click a column heading to sort by it, again to reverse, and a third time to put
  problems first again.
- **Changes since the last check:** for example "OWLTHREE went offline". If something got worse
  while the app was in the background, its taskbar button flashes.
- It checks the Owls again **every 15 minutes** while the app is open. Press **F5** to check now.

**3. Click an Owl** to open its details panel: status, type, serial number (with Copy), software
version, location and IP address (with Copy), plus:

- **Update this Owl** (only when an update is waiting): runs the update now (see "Update prompt"
  under Room PCs). An offline Owl can't update until it's back online, so it's greyed out then.
- **Update tonight:** updates the Owl overnight, once its room is free (see "Overnight updates").
- **Connect to <PC> with TeamViewer:** opens TeamViewer on your PC, connecting to the Owl's room
  PC. The ID comes from the room check. TeamViewer asks for the password itself; Owl Manager
  never sees it. The button says so if a meeting is on.
- **Paired Owl Bar / Paired Owl:** links an Owl Bar to the Owl it works with, one Bar to one Owl.
  The two then sit together in the table and share a room, so moving one moves the other and the
  meeting checks before an update cover both. If their names match (OWLTHREE and OWLTHREEBAR), the
  panel suggests the pair. This link is only in Owl Manager: it doesn't pair the devices
  themselves or change anything in the Nest.
- **Open in Nest:** for restarts, settings and anything else. Double-clicking an Owl in the
  table does the same.
- **Copy details:** copies everything about the Owl, for a ticket or an email.

**4. Buttons**

| Button | What it does |
|---|---|
| Refresh (the arrow next to "Showing 5 devices") | Checks every Owl in the Nest now. |
| Weekly report | Opens the weekly report page (below) and checks the Owls so it shows fresh data. |
| Open in Nest | Shows the Nest itself inside the app. Press **Back to Owl Manager** in the purple bar when you're done. |
| Sign out | Signs you out of the Nest, clears the app's saved session and goes back to the sign-in page. |

Owl Manager never changes Nest settings. The only thing it does in the Nest is press an Owl's
Update button, and only when you choose **Update now** or **Update tonight**.

**5. Weekly report.** It fills itself in from the Nest and the room PCs, whether or not it's open:

- **What needs attention:** one line for each problem, with **Show** to go to it. If Owls have
  updates waiting and their rooms can be checked overnight, one button updates them all tonight.
- **Rooms:** a line for each room with its result and the days its Owl was used. A room passes
  when every check is fine, shows a fault while something is wrong, and counts as fixed if a
  problem earlier in the week has gone. Click a room for the checks, three optional things only a
  person can see (pairing, test call, guidance card) and a note.
- **Rooms without a room PC** can be marked Pass, Fixed or Fault by hand until theirs is set up.
- **Automatic Report Text** writes itself from all of this. **Copy** copies it. You can edit it;
  **Undo my changes** goes back to the automatic text.
- **Saves itself:** every Friday from 16:00 (or over the weekend), while Owl Manager is open and
  signed in, as `Documents\Owl Reports\Owl report, week of <Monday>.html`.
- **Earlier weeks:** **‹ ›** shows them as they were recorded at the time (from version 1.5.0).
- **Owls find their own room:** when a room's PC has the same name as an Owl (OWLTWO and
  OWLTWOBAR go with the PC OWLTWO), the Owl is put in that room. Change it in the Owl's side panel.

| Button | What it does |
|---|---|
| Print (Ctrl+P) | Prints the report, or saves it as a PDF from the print dialog. |
| Save report | Saves it now as `Documents\Owl Reports\Owl report <date>.html` and opens it in your browser. |
| Set up room PCs | Makes `Documents\Owl Reports\Room PC setup\Owl Setup.exe`, with this PC's name, the room key and your rooms inside it (see below). |

The record is kept in `Documents\Owl Reports\Health checks.json`.
## Installing with Owl Setup

**Owl Setup.exe** is one installer for both kinds of PC. It's built next to `OwlManager.exe`
and looks like Owl Manager. Double-click it (no need for "Run as administrator"): when you press Install, Windows asks for an administrator once, and it
installs for everyone who uses the PC. Then choose:

- **Manage Owls** installs Owl Manager in `C:\Program Files\NYMR Owl Manager`, adds it to the
  Start menu for every user (and the desktop, if ticked), and adds a Windows Firewall rule so
  the room PCs can reach it on port 48620 (work and private networks). When it's done,
  **Open Owl Manager** starts it as the person signed in to Windows, not as the administrator.
  Each person signs in to the Nest with their own account.
- **Host Owl** installs the room check on a meeting-room PC (see **Room PCs** below). Only an
  Owl Setup made by **Set up room PCs** can do this, because it carries the room key.

Running Owl Setup again on a PC updates what's there: the button says **Update** when the PC
has an older version. Close Owl Manager first; Owl Setup tells you if it's open.

**Removing:** Settings > Apps > **NYMR Owl Manager** or **NYMR Owl Room Check** > Uninstall
opens Owl Setup's remove screen. It lists what's removed and what's kept, and asks before it
removes anything. Everyone's reports in `Documents\Owl Reports` are kept.

**If its styled screen can't start** (for example, Microsoft Edge has a problem on that PC), Owl
Setup carries on with plain Windows boxes that do the same job. To go straight to those, run
`OwlSetup.exe --plain`.

**Room PCs send to one Owl Manager:** the PC that made their Owl Setup. Owl Manager on another
PC sees the Owls in the Nest, but not the room checks.

## Versions

Owl Manager, the room check and Owl Setup share one version number, in `src/version.h`
(now **1.6.0**). It shows in each program's Properties, on Owl Manager's purple bar, in Owl
Setup and in Settings > Apps. Raise it whenever you change anything: room PCs only take a room
check update that's the same version or newer than theirs.

## Updates from GitHub

Installed copies of Owl Manager check
[the GitHub releases](https://github.com/TomBoldNYMR/nymr-owl-manager/releases) when they open
and every 6 hours. When there's a newer version they ask **"Owl Manager 1.7.0 is available"**.
**Update now** shows a progress screen saying what's being installed, then closes Owl Manager
for a moment and opens the new version. It takes about a minute and needs no administrator. Clicking the version on the purple bar checks straight away.

- **How it installs without an administrator:** Owl Setup (Manage Owls) sets up a Windows task,
  *NYMR Owl Manager Updater*, that runs as the system account. Anyone signed in may start it,
  but it can only do one thing: download the newest release and install it.
- **Signatures:** it only installs a release signed with the key in your Owl Manager on your
  PC, which is the same key the room PCs trust. Owl Setup has the public half built in
  (`src/release_key.h`). Someone who got into the GitHub account still couldn't push a program
  to the PCs. It never installs an older version.
- **PCs on 1.3.0 or older** have no updater: run the new Owl Setup on them once.
- **Copies not installed with Owl Setup** (e.g. the build folder) say an update is available and
  offer to download it.
- **If you move to another PC,** your signing key stays on the old one. Run
  `OwlManager.exe --export-update-key src\release_key.h` there first, or plan to reinstall
  every PC with a new Owl Setup.

**To publish a new version** (on your PC, in your own PowerShell, from the project folder):

1. Raise the version in `src/version.h` and close Owl Manager.
2. Only before the first release: `out\build\x64-Release\Release\OwlManager.exe --export-update-key src\release_key.h`
3. `powershell -ExecutionPolicy Bypass -File tools\release.ps1`: builds and signs, making
   `dist\OwlSetup.exe` and `dist\OwlSetup.exe.sig`.
4. On GitHub, **Releases > Draft a new release**, tag `v1.7.0` (the new version), write what's
   new (Owl Manager shows it), attach both files from `dist`, and **Publish**.

## Changing the icon

All three programs take their icon from one file, `src/owl.ico`. To change it, replace that
file with your own `.ico` under the same name and rebuild. Include the sizes 16, 20, 24, 32,
40, 48, 64, 128 and 256 pixels so it looks sharp everywhere: the taskbar, Start menu, desktop
and File Explorer. Most icon editors can export all of these into one `.ico`.

- **Owl Manager:** run the new Owl Setup on each Owl Manager PC. If the old icon still shows
  on a pinned taskbar shortcut, unpin it and pin it again: Windows keeps its own copy of icons.
- **Room PCs:** they get the new icon with their next update, but only if you also raise the
  version in `src/version.h`.
- The small owl drawn on the purple bar is separate: it's a drawing (SVG) in `src/ui.html` and
  `src/setup/setup.html`, marked `class="logo"`. Change it there if you want them to match.

## Room PCs

**NYMR Owl Room Check** (`OwlRoomCheck.exe`, built next to `OwlManager.exe`) is a small
program for each meeting-room PC that hosts an Owl. It starts with the PC, and every 15
minutes checks the PC and its Owl and sends the day's results to Owl Manager on your PC.

**Installing it:**

1. In Owl Manager, open **Weekly report** and press **Set up room PCs**. A folder opens,
   `Documents\Owl Reports\Room PC setup`, with **Owl Setup.exe** in it. It carries this PC's
   name, the room key, the update key and your rooms.
2. Copy **Owl Setup.exe** to a USB stick.
3. On each room PC, double-click it and sign in as an administrator when Windows asks. Choose
   **Host Owl**, pick the room and press **Install**. It installs to
   `C:\Program Files\NYMR Owl Room Check`, adds a scheduled task that starts it with the PC,
   checks once, and shows whether that check reached Owl Manager.
4. Delete Owl Setup.exe from the room PC afterwards: it contains the room key.

You need an administrator only for that one install. The check then runs as Windows' own
system account, from start-up, whoever signs in (or nobody). Staff keep their normal accounts
and never see a prompt. Its settings folder (`C:\ProgramData\NYMR Owl Room Check`) is open
only to the system account and administrators, so staff can't read the key or change it.

To remove it: Settings > Apps > **NYMR Owl Room Check** > Uninstall on the room PC.

**Checking a room PC now.** Click an Owl to open its side panel. Under **Room PC checks** are
the latest results from the PC in that Owl's room (chosen at
the top of that section). Press **Check now** next to a check, or **Check all now**. The room
PC checks in with Owl Manager every 30 seconds, picks up the request, runs the check and sends
the result back. If it doesn't answer within 90 seconds, the panel says so: the PC is probably
off.

**Devices list.** The **PC** column shows whether each Owl's room PC is **Logged in** or
**Logged out** (hover for who and since when; click the Owl for more). **Location** shows the
room you chose for the Owl. **IP Address** only appears when Owl Manager is started with
**Run as administrator**; otherwise the IPs are left out of the screen, copied details and
saved reports.

**Update prompt.** When an Owl comes online (or a new update appears for an online Owl) and
it has a software update waiting, Owl Manager asks "Update <Owl>?" and flashes its taskbar
button if it isn't in front. **Update now** (or **Update this Owl** in the side panel) runs the
update from Owl Manager: it opens the Owl's page in the Nest out of sight, presses its Update
button (and the confirm button, if the Nest asks), then checks the Nest every 30 seconds. A
progress line on the Devices page and in the side panel shows **Update started → Restarting →
Back online on <version>**, and the taskbar flashes when it's done. If the Update button can't
be found or is greyed out, or the Owl isn't back on a new version within 30 minutes, the line
turns red with an **Open in Nest** button that shows the page with the Update button
highlighted. **Not now** (or Esc) leaves it; you're asked again the
next time that Owl comes back online. Owls already online with an update when Owl Manager
opens aren't prompted; they show the orange **!** as before.

**Never during a meeting.** If the room PC in the Owl's room has its camera or microphone in
use, no update prompt is shown: you get a short message instead, and Owl Manager asks once
the meeting has ended ("The meeting in MIC has finished…"). The side panel's Update button is
held back in the same way. Room PCs report a call starting or ending straight away (room
check 1.2.0.0 and later). If an Owl has no room set, or its room PC hasn't reported today,
Owl Manager can't tell and the prompt says to check the room is free first.

**Overnight updates.** **Update tonight** (in the side panel, or on the update prompt) starts an
Owl's update between 22:00 and 05:00. Nobody is there to check the room, so it only starts while
the room's PC is reporting and says the Owl hasn't been used for 30 minutes. If it can't tell,
it waits. Owls update one at a time. The Owl shows **Tonight** in the list until then, and you
can cancel it. If it didn't happen by 05:00, a red line says why (offline, room in use, room PC
not reporting, Owl Manager closed) with **Try again tonight**. For it to work:

- Leave this PC on and plugged in, with the lid open, Owl Manager open and signed in to the
  Nest. Locking the screen is fine. Owl Manager stops Windows going to sleep while an update is
  due, and asks before it closes.
- The room PC must stay on too, with the room check installed. Logged out is fine.
- The hours are `NIGHT_START` and `NIGHT_END` in `src/ui.html`.
**Sign-outs.** The room check keeps running when nobody is signed in to the room PC. It
notices a sign-out within about 10 seconds and tells Owl Manager straight away. Owl Manager
then shows it under **Room PCs** on the Devices page ("OWLONE (Park Street) was signed out at
17:42"), pops up a message, flashes its taskbar button if it isn't in front, and labels that
room's Owls **PC signed out** until someone signs in again. A locked screen still counts as
signed in. The times are also kept in the day's report.

**Updates.** When you change the room check, rebuild, and keep the new `OwlRoomCheck.exe` next
to `OwlManager.exe`. Each room PC notices at its next check-in that Owl Manager has a different
copy, downloads it, swaps it in and restarts itself. Nobody needs to touch the PC or enter an
administrator password. To be safe:

- Owl Manager signs each update with a private key it made the first time it ran, kept in your
  Windows account, encrypted by Windows. The install files carry the matching public key, and a
  room PC only uses an update whose signature checks out. Nobody else on the network can make a
  room PC run their program.
- A room PC never goes back to an older version: raise the version in `src/version.h` when you
  make a change (an unchanged version still updates if the file differs).
- The side panel shows each PC's room check version, and "updating to …" while it catches up.
- The signing key belongs to your Windows account on this PC. If you move Owl Manager to
  another PC or account, it makes a new key, so reinstall the room check with a new Owl Setup
  from **Set up room PCs**.

**What it checks.** It only reads; it changes nothing on the room PC:

- the Meeting Owl and Owl Bar show up as connected devices, with no problem reported;
- who is signed in, whether Windows is waiting to restart, and whether the PC is locked on
  (never sleeps, and the power button or Start menu can't shut it down);
- when Windows last installed an update, and the Teams version and when it last updated;
- whether TeamViewer is running, and free space on drive C:;
- **whether the Owl was used:** Windows records when each app starts and stops using the camera
  or microphone (Settings > Privacy > Camera). Each use counts as a session, for example
  "Teams 09:30–11:02". A day with reports but no use is **Not used**.

**How the results get to you.** The room PC connects to your PC by its network name on port
48620 and sends a short text report with a key that only Owl Setup carries. Owl Manager must be
open to receive it. If it isn't, the room PC keeps the results (in
`C:\ProgramData\NYMR Owl Room Check`) and sends them when it can, for up to two weeks. Results
are saved in `Documents\Owl Reports\Room checks`, one file for each room PC each day. Owl Setup
adds the firewall rule; if you run Owl Manager from somewhere else, Windows may ask the first
time whether to let it through: allow it on the domain or private network.

**If you move Owl Manager to another PC**, press **Set up room PCs** there and run the new Owl
Setup on each room PC, because Owl Setup names the PC to send to.

**Antivirus.** Both programs are plain, unpacked Windows programs with NYMR's name in their
version details. The room check never downloads or runs anything and never listens on the
network. Antivirus software can still distrust a program it has never seen. To stop that for
good, have IT sign both files with NYMR's code-signing certificate, or add
`C:\Program Files\NYMR Owl Room Check` as an exclusion in FortiClient.

## Staying signed in

- **Your Nest session** is kept between launches (in `%LOCALAPPDATA%\NYMR Owl Manager`), as a
  browser would. Most days you won't see the sign-in page at all. Press **Sign out** if you want
  to sign in every time.
- **Remember my login:** when you sign in with an email and password, the app's built-in Edge
  browser offers to save them, just as Edge does. Next time it fills them in for you. They're
  stored by Edge, encrypted for your Windows account. The app itself never reads them. Anyone
  who signs in to Windows as you could use them, so lock your PC when you leave it. If you sign
  in with Google or SSO, that provider remembers you instead.
- **Keep me signed in** (a tick box on the purple bar of the sign-in page, on by default): the
  Nest's sign-in normally ends when the app closes, because its cookies are the kind a browser
  throws away on closing. With this ticked, the app keeps them for 30 days and opens straight to
  your Owls, with no sign-in page. They stay in the app's own browser data for your Windows
  account. **Sign out** deletes them; untick the box to go back to signing in every time. The
  Nest itself can still end a sign-in sooner (for example after a password change), and then
  the sign-in page comes back as before.
- **Forget saved password** (on the purple bar of the sign-in page) removes the saved email and
  password. **Sign out** doesn't remove them.

If the Nest session ends, the app goes back to the sign-in page by itself.

## Building it (one-off, about 20 minutes, mostly downloading)

You need **Visual Studio 2022 Community** (free):

1. Install Visual Studio 2022 Community from visualstudio.microsoft.com. In the installer, tick
   **Desktop development with C++**. It includes CMake and the Windows SDK.
2. Unzip this folder somewhere, for example `Documents\OwlManager`.
3. In Visual Studio: **File > Open > Folder...** and choose the folder. Visual Studio sees
   `CMakeLists.txt` and sets up the project. The first time, it downloads the Microsoft WebView2
   SDK from NuGet, so you need to be online.
4. In the toolbar, choose the **x64-Release** configuration, then **Build > Build All**.
5. The programs are in `out\build\x64-Release\` (or `out\build\x64-Release\Release\` if you
   build from the command line). Run **Owl Setup.exe** from there and choose **Manage Owls**.
   The build also makes `OwlSetupStub.exe` (the installer with nothing inside) and `owlpack.exe`
   (which puts the programs inside it); you don't need either.

The app uses the Microsoft Edge WebView2 Runtime, which is already part of Windows 10 and 11.
If the app says it's missing, install the "Evergreen" WebView2 Runtime from Microsoft.

If your PC blocks NuGet downloads, ask IT to allow `www.nuget.org` for the first build.

## If the Owl table stays empty

The app reads the Nest Devices page as it looks today (December 2026). If Owl Labs redesigns
that page, the table may stay empty or miss the update warning, and the status line at the
bottom of the window says so. Send the message to Claude and the code can be adjusted.
