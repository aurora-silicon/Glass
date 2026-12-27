# AppleCentauriBluetooth

N1 (J813, J815) Windows kernel driver: Beta ACIPC, native controller startup,
BTHX command/event and classic/LE ACL transport.

Read [the source-port status and platform prerequisites](../AppleCentauriCommon/WINDOWS.md)
before building or attempting installation.

On J815 (T8142, Windows 11 ARM64 26100) the radio starts, LE scanning finds
devices, a classic inquiry completes, and an LE mouse pairs and works. Classic
devices pair with Secure Connections: AirPods pair and play audio (A2DP).
Turning the radio off and on in Settings resets the controller in place; that
has not been tried on hardware. `UnsupportedFrames` counts the firmware's own
debug messages on ring 12 and is not an error.

Voice (SCO/eSCO) data: the driver routes voice over HCI at startup and after a
controller reset, follows the one voice link the stack sets up, and carries its
packets on rings 3 (out) and 9 (in). The Windows stack does not pass voice data
through BTHX, so an audio driver for the hands-free HCI bypass takes it through
the kernel-only `IOCTL_CEN_BT_SCO_*` requests in `CentauriBluetoothIoctl.h`.
While a voice link is up, the rings are polled at the full rate with the display
off too: the receive ring holds only 30 ms of voice.
That audio driver is separate; nothing here has run on hardware yet.

Not implemented: ISO, so no LE Audio; power-state recovery.
