# H17G (J813) IOMFB client: failure model

Written before `AppleDcpIomfbV26ClientCore.c`. The client answers the DCP's
IOMFB callbacks and drives the start-up and client-open sequence over an
injected synchronous call op (the same model as the J414s client: a callback
handler issues its nested calls, returns, and the runtime then acks). It owns
no transport, mapping or timer. Reference: Linux e50ba38 as captured in the
side-session spec linux-j813-dcp-startup-spec.md (sections 3 and 4).

## Ways it could fail

1. Wrong wire tag. Five H17G methods differ from their H17P numbers (A029,
   A039, A038, A037, A035). On H17G wire A035 is update_notify_clients, not
   get_dfb_compression_info. Sending the H17P tag calls a different method.
2. Wrong sequence. A401, A427, then exactly the 21 client-open steps, then
   A412; the D121 chain in its 14-step order; A000 with value 1 (H17P sends
   0). A missing or reordered step leaves the firmware in a state Linux never
   reaches.
3. A forbidden call. A413 set_digital_out_mode (fails on an iBoot-lit
   display, the timing generator then never starts), A471 update_dfb (AXI read
   error), A473 set_power_state (power state 0 freezes the panel), a repeated
   A411 after client open (wedges the command channel). The client must never
   emit them.
4. Early ack of a deferred callback. D000, D100, D121, D206, D207 and D582 may
   only complete after their nested call has completed.
5. A reply that is too small or malformed for what Linux writes: D114 must
   start with 'd' (empty dictionary) or the DCP NMIs about an hour later; D006
   must carry 1.0 (0x10000) at +0x24, +0x28, +0x2c or the DCP faults at DVA 0;
   A472 must request a 4-byte output or the firmware stops answering.
6. Writing past the reply buffer. H17G performs no per-callback size check, so
   a callback can arrive with a shorter out_len than Linux assumes. The client
   writes min(reply size, out_len) bytes and counts the shortfall; it never
   overruns.
7. Reading past the request. Every request field read is bounded by in_len;
   a short request is answered with zeros and counted, never dereferenced.
8. Physical addresses wrong. D411 must return DVA == physical address for the
   seven windows (disp-0..4, bw scratch, doorbell) by index; index >= 7
   returns ret 1. D003 returns the scratch and doorbell physical addresses,
   or zeros when the request's null flag is set.
9. Buffer bookkeeping. D451 ids are 1..127 (0 reserved), first free; the reply
   carries the first page's physical address, the DVA and ALIGN(size, 4K);
   allocation is ALIGN(ALIGN(size, 4K), 16K). D201 must map the same DVA in
   the PIODMA stream and reject otherwise; D202 unmaps only on a DVA match;
   D454 releases PIODMA first. A stale or unknown id is rejected, never freed
   twice.
10. Property transfer abuse. D127 opens at most one transfer, 0 < length <=
    1 MiB; D128 chunks must fit; D129 requires the 0xd3 header and frees the
    buffer whatever the outcome; a new D127 while one is open is refused.
11. Unknown callbacks. Answer with zeros and let the runtime ack (Linux
    behaviour), count them and keep the last tag; never treat them as fatal.
12. Lost observations. D590 completions, D300 NITS (ids 15/19 scaled by the
    D414 Brightness_Scale), D594 backlight-enable requests and D575 hotplug
    are recorded for the platform; they are observations only.
13. Re-entrancy. A nested call failing inside a deferred callback must still
    produce the callback's reply (byte 0 = 0) and a recorded step/status, not
    an abandoned stack.

## Tests

`tests/AppleDcpIomfbV26ClientCoreTests.c` drives the client against a
scripted DCP whose A401 delivers a callback storm (D121 with its chain, D582,
D000, D100, D206, D207, D411 for every index, D003, D451/D201/D202/D454,
D114, D006, D125, D127-D129, D130, D209, D300, D408, D414, D575, D585, D590,
D593, D594 and an unknown tag). It checks the exact wire sequence and every
reply byte. `tests/H17GLinuxTables.h` is generated from the Linux source
(tools/gen-h17g-linux-tables.py) and pins the method tags, the H17G aliases
and the set of handled callback numbers independently of the client's own
tables. The hardware gate (5c) is the end-to-end test.
