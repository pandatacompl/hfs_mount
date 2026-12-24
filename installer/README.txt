Pandata HFS Mount for Windows — attach HFS+ / HFSX (Mac OS Extended) volumes with a journal
as a regular drive with a letter: read and write from any program.

EXPERIMENTAL SOFTWARE - USE AT YOUR OWN RISK
This program is experimental. It writes directly to disks and may damage or destroy data.
Back up your data first. You use it at your own risk and take responsibility for the
consequences. To the extent permitted by applicable law, Pandata Sp. z o.o. gives no warranty
and accepts no liability for data loss or other damage (see also GNU GPL v3, sections 15-16).
The program is not digitally signed: Windows SmartScreen shows a warning.

GETTING STARTED
  On the first start the program asks you to accept these terms; "Exit" closes it.

  Start -> Pandata HFS Mount (pandata-hfsgui.exe). The program asks for administrator rights (UAC):
  it needs direct disk access.

  1. Pick an HFS+ volume on a disk in the list, or open an image (.img .dd uncompressed .dmg ...).
  2. "Mount read-only" or "Mount read-write". Drive letter: "Auto" or the one you pick.
  3. Before ejecting a disk, press "Unmount". Closing the window and signing out of Windows
     unmount all volumes.

  All disks are listed. Disks with HFS+ volumes, removable disks and images start
  expanded; disks with only Windows volumes are shown collapsed (one line each).

IMPORTANT
  * A volume that was disconnected abruptly (dirty journal) mounts read-only, with a yellow
    warning. The "Replay journal and mount read-write" button CHANGES DATA on the media;
    a backup is saved first (to roll back: Tools -> Undo journal replay).
  * A volume without a journal is written too (a yellow banner says so). It is checked before
    the first write; if the disk is unplugged while writing, up to the last second of work is
    lost and the volume needs a repair here (Tools -> Check and repair volume). Journaled
    volumes need only a journal replay after an unplug.
  * Compressed macOS files can be read; they are not writable. New files are written
    uncompressed.
  * Case in names follows the volume header (HFSX case-sensitive / HFS+ case-insensitive).
  * Owner of new files by default 501:80 (the first Mac user : admin).

COMMAND LINE
  pandata-hfsmount.exe (in the program folder) does the same from a console: pandata-hfsmount scan all,
  pandata-hfsmount mount <image|diskN> [-m X:] [--rw], pandata-hfsmount check, replay, format ...
  Command list: pandata-hfsmount.exe without parameters.

LOGS
  %LOCALAPPDATA%\Pandata\hfsmount\logs\pandata-hfsgui.log (Tools -> Open log folder).
  Journal replay backups: %LOCALAPPDATA%\Pandata\hfsmount\replay-backups.

LICENSE
  Copyright (C) 2026 Pandata Sp. z o.o. Free software under the GNU GPL version 3 or
  later, without any warranty (licenses\pandata-hfsmount-LICENSE.txt). Source code is offered
  where the program is downloaded: https://www.pandata.com.pl
  WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos
  https://github.com/winfsp/winfsp

SYSTEM REQUIREMENTS
  Windows 10 / 11, 64-bit. WinFsp 2.x (installed by this setup).
  Uninstalling the program does not remove WinFsp.
