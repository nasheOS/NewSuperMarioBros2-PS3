# Port status

| Area | State | Notes |
|---|---|---|
| SN Systems SDK 4.75 target selection | Configured | User supplied `C:\usr\local\cell`; actual file layout still needs local verification. |
| VS2012 solution wrapper | Prepared | NMake project; MSVC is not used for PPU compilation. |
| PPU compiler probe | Prepared, unverified | Requires the user's installed SDK to validate flags and headers. |
| PPU link / SELF packaging | Not validated | SNC startup/link flags must be taken from the installed SDK's own sample project. |
| PS3 OS layer | Not implemented | Win32 sync, threads, timers and file I/O remain. |
| PS3 controller/audio frontend | Not implemented | Needs cellPad and cellAudio integration. |
| RSX renderer | Not implemented | Needs a PICA-to-RSX backend. |
| Generated NSMB2 code | Not present in uploaded archive | User's own generated output is needed later. |
| Playable EBOOT | Not available | No claim of a working game build is made. |
