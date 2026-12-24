# Pandata HFS Mount

Reads and writes HFS+ / HFSX (Mac OS Extended) volumes on Windows 10 / 11 (64-bit) through WinFsp.

## Build

Qt 5.14.2 with MinGW 7.3.0 (x86_64), WinFsp 2.x with the "Developer" feature.

    .\build.ps1               # release build into build\
    .\build.ps1 -Installer    # installer (needs NSIS)

Developed by PANDATA, https://www.pandata.com.pl

## License

Copyright (C) 2026 Pandata Sp. z o.o.

This program is free software: you can redistribute it and/or modify it under the terms of the
GNU General Public License as published by the Free Software Foundation, either version 3 of
the License, or (at your option) any later version. It is distributed WITHOUT ANY WARRANTY.
See [LICENSE](LICENSE). Third-party components: [installer/THIRD_PARTY.txt](installer/THIRD_PARTY.txt).

WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos
https://github.com/winfsp/winfsp
