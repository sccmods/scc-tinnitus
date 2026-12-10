# TINNITUS

Very faint by default: sensitivity 0.2, ringing volume 8%, muffling 5%, and a 4-second fade. Silenced shots are ignored; an explosion counts as two loud shots.

Gunfire you hear (yours, your partner's, the guards') builds up a ringing in your ears and muffles the
rest of the game's sound. Closer shots count more and explosions a lot; silenced shots count only if
you set them to. When the shooting stops it fades away. Sensitivity, fade time, distance, ringing
volume, muffling and silenced shots are settings.

Only your own sound changes: safe in co-op, each player can set it differently.

The game ships no ear-ringing sound (its one ringing event has no audio), so the mod plays its own tone.
A 16-bit PCM `ConvictionTinnitus.wav` next to the ASI replaces it.

## Install

In [SCC Mod Manager](https://github.com/sccmods/modmanager), press **+** and pick **TINNITUS**.

## Notes

- [tinnitus](https://github.com/sccmods/notes/blob/main/tinnitus.md)

## Build

Clone [sccmods/modmanager](https://github.com/sccmods/modmanager), run `clone.bat` (puts this repo in
`mods\Tinnitus\`), then `build.bat Tinnitus`. Needs Visual Studio 2022+ with the x86 C++ tools.

`tests\xa24.cpp` checks the XAudio2 2.4 vtable slots the mod uses against the installed `XAudio2_4.dll`
(silent): `cl /nologo /EHsc xa24.cpp ole32.lib` from an x86 prompt, then run `xa24.exe`.
