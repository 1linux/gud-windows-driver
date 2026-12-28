# Third-party code

## Microsoft Indirect Display Driver Sample

`src/GudUsbDisplay/Driver.cpp`, `Driver.h`, `Trace.h` and the project files are derived from
[Windows-driver-samples, video/IndirectDisplay](https://github.com/microsoft/Windows-driver-samples/tree/main/video/IndirectDisplay).

Copyright (c) 2015 Microsoft. Microsoft Public License (MS-PL), see [LICENSE](LICENSE).

## GUD protocol definitions

`src/GudUsbDisplay/GudProtocol.h` is derived from `include/drm/gud.h` of the Linux kernel.

Copyright 2020 Noralf Trønnes. MIT License:

> Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
> documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
> rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
> persons to whom the Software is furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
> Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
> WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
> COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
> OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

## GUD tunnel

`src/GudUsbDisplay/tunnel.cpp`, `tunnel.hpp` and `gud_tunnel.h` are unchanged copies from gud-android (`protocol/`).

Copyright (c) 2026 Helmut Gruber. MIT License, same text as above.
