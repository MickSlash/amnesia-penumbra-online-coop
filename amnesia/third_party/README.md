# ENet

Vendored from https://github.com/lsalzman/enet/tree/v1.3.18 (tag v1.3.18).
Upstream source and MIT license are retained in `enet/`.
Only the Windows transport sources are compiled by OnlineCoop.props; upstream
CMake also supports Unix. No game assets are included.

# OpenAL Soft

`openal-soft/x64/OpenAL32.dll` è `bin/Win64/soft_oal.dll` di OpenAL Soft 1.25.2,
dal pacchetto ufficiale `openal-soft-1.25.2-bin.zip` (SHA256
`67a0c4b800bd860c93c04f38caf8cbe4875f9c84700ac430efc451f70e265434`, uguale a
quello indicato da GitHub), non modificato e rinominato come dice il suo
`readme.txt`. Licenza LGPL 2 o successive (`COPYING`); origine dei sorgenti in
`SOURCE.txt`. È l'unico binario di terzi nel repository: va nel pacchetto accanto a
`Lux.exe` (`tools/CopyRuntime.ps1`), altrimenti sui PC senza OpenAL x64 Windows
carica quello a 32 bit della cartella del gioco (errore 0xc000007b).
