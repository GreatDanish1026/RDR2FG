# RDR2FG

A ReShade add-on that is to add NVIDIA DLSS frame generation to Red Dead Redemption 2 (DX12), on top of
the game's own DLSS. Story mode only.

**Status: probe (0.0.x).** It logs the game's DLSS calls and can capture frames; it changes nothing yet.

## Build and install

```
.\build.ps1 -Install
```

Needs Visual Studio 2022+ with the C++ x64 tools. Installs `RDR2FG.addon64` next to `RDR2.exe`, plus ReShade
(with add-on support) as `dxgi.dll` and a starter `ReShade.ini` when the folder has none.

In game: Home opens ReShade, the RDR2FG tab shows what was seen. F10 writes `RDR2FG-frame-N.txt`.
The log is `RDR2FG.log` next to `RDR2.exe`.

Credits: GreatDanish.
