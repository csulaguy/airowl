AIROWL 0.22 - Cisco Aironet 340/350 PC Card driver for OS/2 (NDIS 2.0.1)
=======================================================================

With IBM's Card Services (PCMCIA.SYS) loaded it works through it like any PC Card driver, so
CF cards, modems etc. keep working next to it, and it handles removal, reinsertion and suspend.
Without Card Services it sets the socket up itself (82365-compatible controller at 3E0h, as in
the ThinkPad 7xx). Interrupt or polled operation. In interrupt mode
the system timer also picks up any interrupt that got lost. Sets SSID and WEP keys (40/104-bit)
from PROTOCOL.INI; the card does the encryption.

Files
  AIROWL.OS2    the driver             -> C:\IBMCOM\MACS
  AIROWLV.OS2   same driver, verbose at boot by default (use one or the other)
  AIROWL.NIF    MPTS description       -> C:\IBMCOM\MACS
  AIROSTAT.EXE  link, AP, signal, counters, log (AIROSTAT /LOG)
  AIROTEST.EXE  DOS: bring the card up and associate without any driver (boot this floppy)
  PROTOCOL.SNP  PROTOCOL.INI section to paste

First test under DOS (boot this floppy)
  A:\AIROWL\AIROTEST /IO=140 /SSID=yournet [/WEP=0123456789]
  It shows the socket registers, the card's CIS, MAC, firmware, then link changes and any
  frames heard for 20 seconds.

Install under OS/2
  1. Copy AIROWL.OS2 and AIROWL.NIF to C:\IBMCOM\MACS.
  2. CONFIG.SYS: replace   DEVICE=C:\IBMCOM\MACS\CISCOPCM.OS2
                    with   DEVICE=C:\IBMCOM\MACS\AIROWL.OS2
     It must stay after DEVICE=C:\IBMCOM\PROTMAN.OS2.
     IBM's PC Card stack (PCMCIA.SYS, IBM2SS01.SYS, ...) can stay. With it, the card is set up
     when the protocols bind (during NETBIND), not while CONFIG.SYS loads. Don't let anything
     else claim the Aironet: no CISCOPCM.OS2, and no Cisco entry in AUTODRV2.INI.
     Without Card Services (or with CARDSERVICES = "NO") the driver sets the socket up at boot.
     TIMER0.SYS is not needed.
  3. PROTOCOL.INI: add the [AIROWL_nif] section from PROTOCOL.SNP and change the protocol's
     Bindings line from CISCO350_nif (or whatever it was) to AIROWL_nif.
  4. Reboot. The driver prints its settings while CONFIG.SYS loads; AIROSTAT /LOG shows them later.

PROTOCOL.INI keywords
  IOBASE     64-byte I/O window (default 0x140). One value, a list tried in order
             (IOBASE = 0x140, 0x240, 0x280) or AUTO. A window is skipped if anything already
             answers there, and used only if the card then answers commands there.
             On a 755CX avoid 0x180 (fast IR at 1A0h) and 0x300 (Mwave MIDI at 330h).
             AUTO tries 140 240 280 2C0 340 180 300 100.
  INTERRUPT  IRQ for the card, 0 = polled (default). A list is tried in order
             (INTERRUPT = 15, 3, 0) or AUTO (15 9 11 3 4 7 5 10, then polled). An IRQ is
             skipped if another OS/2 driver owns it or another device is already raising it,
             and used only if a test interrupt from the card actually arrives on it.
             If nothing in the list works the driver runs polled rather than failing.
             Polled needs no IRQ and no TIMER0.SYS.
  SOCKET     0-3, default: the first socket with a card in it
  MEMWINDOW  free 4 KB at this paragraph (default 0xD000), used only during setup; list or AUTO
  SSID       network name; leave out to keep the one stored on the card
  WEPKEY1-4  10 or 26 hex digits;  TXKEY = 1-4;  AUTH = "OPEN" or "SHARED"
  ADHOC      "YES" for ad-hoc;  CHANNEL = 1-14 (ad-hoc)
  TXPOWER    transmit power in mW, one of the levels the card offers (350: 1 5 20 30 50 100)
  ANTENNA    "BOTH" (default, diversity), "RIGHT" or "LEFT"
  CARDSERVICES  "NO": set the socket up directly even when PCMCIA.SYS is loaded
  RATES      Mb/s the card may use, "1,2,5.5,11" or e.g. 11 (fixed); default: all the card supports
  WEPSAVE    "YES" also writes the keys into the card's flash (default: RAM only)
  VERBOSE    "YES": print every step while loading (socket registers, CIS tuples, each I/O and
             IRQ tried and why it was skipped, card capabilities and stored settings, what was
             written). "PAUSE": same, then wait 10 s. AIROWLV.OS2 defaults to YES.
  LINKWAIT   seconds to wait at boot for association and print SSID/AP/channel/signal
             (default 0; 6 in AIROWLV.OS2). The driver keeps trying after that either way.

Not yet: suspend/resume (re-run after resume = reboot), card swapping, WPA (the 350 can't do
WPA2 at all; WPA-TKIP would need a supplicant).

Licence: BSD (see LICENSE). Card code derived from the Linux airo driver's BSD-licensed sources.
