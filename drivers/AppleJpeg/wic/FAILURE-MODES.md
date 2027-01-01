# JPEG decoder plug-in: what can go wrong

`AuroraJpegWic.dll` is a Windows Imaging Component decoder. It wraps the JPEG decoder that Windows has: everything about a file
(size, metadata, colour profile, thumbnail, scaled copies) comes from there. Only the pixels of a large picture at full size come from
the JPEG engine (`AppleJpeg.sys`), and whenever that does not work, Windows' decoder delivers them too.
`wic-decode-test.exe` (T) checks each point on a Mac; the host test (H) needs no Windows.

| # | What can go wrong | What the plug-in does | Test |
|---|---|---|---|
| J1 | Windows has two decoders for one file and takes its own | Nothing: the plug-in cannot ask to go first. It answers with the same abilities as Windows' decoder | T prints the decoder Windows chose |
| J2 | No JPEG engine or driver on this PC, or the engine waits for a restart | Windows' decoder delivers the pixels | T without the driver |
| J3 | A JPEG the engine cannot decode: progressive, CMYK, RGB, 12 bits, odd sampling, no Huffman tables | Not accepted when Windows asks; a program that insists on the plug-in gets Windows' pixels | T, H |
| J4 | A file that was cut off or damaged. The engine may hang on it until the driver's limit of 2 s | The end marker and every restart marker are looked for first; without them the engine never sees the file | H |
| J5 | Damage that only the engine finds | The engine reports an error, Windows' decoder delivers what can be saved. After three time-outs in a row the process stops asking the engine | - |
| J6 | More pictures behind the first one (phones store a second copy there) | Only the bytes up to the end marker are sent | H |
| J7 | Plug-in and Windows' decoder read one stream and move its position under each other | Windows' decoder gets a stream with a position of its own, one lock for both | T with threads |
| J8 | Colours differ from those of Windows' decoder | Same equations, same weighting between colour samples | H against libjpeg, T against Windows |
| J9 | A program asks for the picture row by row or in tiles | The decoded picture is kept until its last corner was delivered; a picture that is asked for again stays until the program is done with it | T |
| J10 | A program asks for a scaled, rotated or other-format copy | Handed on to Windows' decoder | T |
| J11 | Row length or buffer too small, rectangle outside the picture | Handed on to Windows' decoder, which refuses it with the right error | T |
| J12 | A program that keeps a picture open blocks an update of the driver | The driver is open only while the engine decodes | - |
| J13 | The picture takes memory: 1.5 to 3 bytes per pixel | Given back as in J9. Above the driver's limit of 256 MB, Windows' decoder does the work row by row | - |
| J14 | The plug-in wraps itself | Windows' decoder is made by its class, not by "a JPEG decoder" | T |
| J15 | A program asks for an interface that the plug-in does not know and from there for the frame again: it would get Windows' frame, and two objects where COM promises one | Every interface that Windows' JPEG decoder has is wrapped (metadata blocks, progress, JPEG tables); for any other the answer is "no such interface" | T |
| J16 | The colour plane has another size than the program expects: without "preserve subsampling" Windows may choose it | Windows' decoder is asked for the size; if it is not that of the file, Windows delivers | T |
| J17 | Without an engine every large file is read and checked before that is noticed | The driver is looked for first. After three time-outs the plug-in no longer offers itself for a file | - |
