# ProRes decoder plug-in: what can go wrong

Written before the code. `AuroraProResDec.dll` is a synchronous Media Foundation decoder for programs that open ProRes `.mov` files.
It sends whole frames to `AppleProRes.sys` and turns the engine's 4:2:2 or 4:4:4 picture into P010 or NV12.
`mft-decode-test.exe` (T) checks each point on a Mac; it registers the plug-in for its own process only.

| # | What can go wrong | What the plug-in does | Test |
|---|---|---|---|
| P1 | Windows describes the stream with another subtype than the plug-in is registered for, so it is never asked | Takes the sample entry code under both bases: in file order on `MFMPEG4Format_Base` (what Windows 11 uses for these files), as a FOURCC on `MFVideoFormat_Base` | T opens a file through the source reader and prints the subtype |
| P2 | The stream type has no picture size (Windows promises only the sample description) | Reads size, colours and field order from the sample description, with every length checked | T, host test with cut and lying descriptions |
| P3 | No ProRes engine or driver on this PC, or the engine waits for a restart | The object is not created, the program looks for another decoder | T without the driver |
| P4 | Interlaced video: the engine cannot decode it | Refused with the stream type, whether its attribute or the sample description says so, before playback starts; a frame that says so later ends the stream with an error | T, clip `interlaced`, by hand |
| P5 | A damaged frame | Dropped, the next one is shown; the driver checks every length before the engine sees the frame | T, clip `damaged` |
| P6 | A frame of another size than the stream says | Format change to the program, then the same frame again; never a write past the program's buffer | T, clip `resize` |
| P7 | The program's buffer has other row lengths or more rows than the picture, padding at its end, or is too small | Uses the buffer's own rows; a row length whose picture needs more than 32 bits is refused; too small is an error, and the frame stays for a larger buffer | T with tight, wide and short buffers, host test |
| P8 | Odd width or height (4:4:4 only for the width): P010 and NV12 cannot have it | Rounded up, last row and column repeated, the real size given as display aperture | T, clip `odd` |
| P9 | Chroma one row or half a pixel off, or 10 bits cut instead of rounded | Rows averaged in pairs; 4:4:4 filtered around the left sample, where Windows expects it | T against the picture of another decoder, host test |
| P10 | Colours washed out: HDR shown as SDR, BT.601 for HD | Colour codes from the stream type, else from the sample description, else by picture size | T, clip `hdr` |
| P11 | Wrong time stamps after a seek or a flush | Each frame carries its own time; flush drops the one that waits | T seeks |
| P12 | Two programs or threads use it at once, or a program dies in a frame | One lock per object; the driver queues frames and ends them with their program | T with four readers |
| P13 | A sample made of several buffers, or with padding behind the frame | Joined into one; the frame's own size counts | T |
| P14 | Alpha of 4444 is lost | Known: the engine leaves it out and P010 has no place for it | - |
| P15 | Too slow for 4K60 | Engine and conversion are measured per frame | T, clip `uhd`, prints ms per frame |
| P16 | A program that keeps the plug-in open blocks an update of the driver, or finds the old driver gone | The driver is open from the first frame to the end of the stream; after an error the next call opens it anew. A paused player still holds it | - |
| P17 | A small file whose header claims a huge picture takes gigabytes of memory | The driver's limit is checked before any memory is asked for | - |
| P18 | A sample that cannot be read, one without a buffer for example, blocks the frames after it | The error is returned and the sample dropped, so the next frame is taken | T |
