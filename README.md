Antivirus & Windows Defender Notice (False Positives):
------------------------------------------------------
If Windows Defender or your antivirus software flags dinput8.dll (often as a generic or machine-learning detection like "Wacatac", "Sabsik", or "Tiggre"), this is a known false positive common to PC game mod loaders.

Why this happens:
- DLL Proxying: To load mods without modifying XANADU.exe on disk, TxtModLoader uses a custom dinput8.dll proxy in the game folder. Antivirus heuristics frequently flag custom DLLs named after Windows system libraries.
- Runtime Memory Patching: All hooks, codecaves, and script patches in mods\01_guardian_spirits.txt are applied directly to the game's memory at runtime using standard Windows APIs (such as VirtualAlloc and VirtualProtect). Automated scanners often mistake this behavior for malware injection.
- Unsigned Binary: Like most independent open-source game mods, dinput8.dll does not carry a paid commercial code-signing certificate, which causes Windows SmartScreen and Defender to treat newly compiled builds with extra caution.

Safety & Verification:
- dinput8.dll was written cleanly from scratch specifically for this mod loader and contains zero third-party binaries, network calls, or telemetry.
- All mod logic, memory addresses, and UI definitions are human-readable in plain text inside mods\01_guardian_spirits.txt and modloader.ini.
- Release SHA-256: 50bf2bd1ee38937b9704361386fb26dbe56b14e17d01eecc7fdfc65b96ab8274
- VirusTotal Scan: https://www.virustotal.com/gui/file/50bf2bd1ee38937b9704361386fb26dbe56b14e17d01eecc7fdfc65b96ab8274
- If Windows Defender quarantines dinput8.dll, you can restore it and add an exclusion for your Xanadu Next installation folder in Windows Security -> Virus & threat protection -> Manage settings -> Exclusions.


  this issue is SPECIFICALLY only with the 32 bit version of the loader. i have submitted the file to bitdefender and microsoft for clearance, hopefully i can take this warning shit down soon. also, i just copy/pasted this from the xanadu next mod because its the same exact file, im just bundling my mods that use the mod loader with said mod loader and thats the only 32 bit one ive got using it so far.


TxtModLoader — Universal .txt Mod Loader
==========================================

What is this?
-------------
TxtModLoader is a one-time drop-in mod loader DLL. Instead of compiling a new
C++ DLL for every game, you drop this DLL into a game folder and put simple
.txt mod files inside the "mods\" folder.

Quick Setup (3 Steps):
----------------------
1. Pick the right folder for your game:
   - Most modern Steam/PC games are 64-bit -> use "x64\version.dll"
   - Older games are 32-bit -> use "x86\version.dll"
   (Tip: If the game fails to start or says 0xc000007b, try the other one.)

2. Copy into your game's main folder (next to Game.exe):
   - version.dll  (from x64\ or x86\)
   - modloader.ini
   - mods\        (put your .txt mod files in here)

   Note on DLL name:
   "version.dll" works out of the box for most games. If a game doesn't load
   version.dll, you can rename version.dll to any of these:
     winmm.dll, dinput8.dll, dxgi.dll, xinput1_3.dll, xinput1_4.dll,
     xinput9_1_0.dll, dsound.dll, msimg32.dll

3. Launch the game!
   - Check "modloader.log" in the game folder to see loaded mods or errors.

Useful Hotkeys:
---------------
- F10 : Open/hide the in-game Mod Menu GUI!
        (Automatically draws inside DX11, DX9, and OpenGL games, and opens a
        standalone popup window on other engines. Saves your settings to
        mods\mod_settings.ini automatically.)
- F5  : Hot-reload all .txt mods in-game without restarting!
- F9  : Open/hide the live Debug Console window.

How to Ask Antigravity to Make a Mod Using This Loader:
-------------------------------------------------------
In any new game project, just tell Antigravity:
  "Use my universal mod loader in (mod loader location) (read AI_MOD_GUIDE.md)
   and create a .txt mod for (Game Name) that does (what you want)."


  YOU DO NOT NEED MY PERMISSION TO USE THIS FOR ANYTHING. YOU HAVE MY CONSENT TO USE THIS MOD LOADER AS YOU SEE FIT, YOU DO NOT NEED TO CREDIT ME NOR ANYONE ELSE. 
