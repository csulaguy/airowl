OWLCS 0.3 - PC Card Services for OS/2 on 82365-type sockets
================================================================

OWLCS.SYS takes the place of IBM's PCMCIA.SYS (Card Services) and IBM2SS01.SYS
(Socket Services) on machines with an Intel 82365SL-compatible PC Card controller
at 3E0h, such as the ThinkPad 7xx. It uses the same device name (PCMCIA$) and
the same calling convention, so client drivers work unchanged: AIROWL, 3Com's
ELPC3, and IBM's own PCM2ATA and AUTODRV2.

How it differs from IBM's:
 - a card is powered and reset as soon as it is inserted and stays powered while
   it is in the socket (IBM's powers it only when a driver configures it, and
   again on every configure and release);
 - insertions and removals are seen by polling 32 times a second: no IRQ is
   needed for socket status changes;
 - after a suspend, a card that lost power is powered again, its configuration
   and windows are restored, and drivers get a resume event;
 - it hands out an I/O range only if nothing answers there, never one that
   overlaps the IDE, serial, parallel, game or video ports, and never an IRQ
   that another driver has unmasked.

CONFIG.SYS
----------
Replace IBM's two lines

  BASEDEV=PCMCIA.SYS /P
  BASEDEV=IBM2SS01.SYS /s0=2

with

  BASEDEV=OWLCS.SYS

and copy OWLCS.SYS to C:\OS2\BOOT. Also REM out $ICPMOS2.SYS (IBM's power
management add-on for PCMCIA.SYS) and VPCMCIA.SYS (DOS-session support).
PCM2ATA.ADD and AUTODRV2.SYS can stay.

Options (all optional):
  /V                  more detail on the boot screen
  /IO:100-3FF         I/O range to hand out, up to 4 ranges: /IO:100-1FF,300-3FF
  /IRQ:15,10,11,9,5,3 IRQs to hand out, in order of preference
  /MEM:D000-DFFF      upper memory (as segments) for the memory windows; the
                      first free 4 KB page per socket is OWLCS's own

CSSTAT.EXE shows the sockets, the cards, which driver has which I/O range,
IRQ and window, and OWLCS's log:   CSSTAT /LOG

IBM's PC Card Director (EZPLAY2.DLL, in the "PC Card Director" folder) works
with OWLCS: it calls Card Services through the PCMCIA$ IOCtl (category 0Dh,
functions 4Fh and 60h), registers with an event semaphore, lists the drivers
using each socket (GetFirstClient, GetNextClient, GetClientInfo), and uses
IBM's private VendorSpecific calls (events, socket counts, resource map, the
resource record of a socket, its options). OWLCS answers all of them. Its Auto
Configurator utility needs AUTODRV2.SYS loaded and its ATA mount utility needs
PCMSSDIF.SYS loaded: those talk to their own drivers, not to Card Services.

Not done yet: memory-card functions (OpenMemory, ReadMemory and the other MTD
calls), so SRAM and flash memory cards don't work; 3.3 V cards (these sockets
are 5 V only); PC Card Director's "slot close" (power a socket off behind a
password: VendorSpecific 1,4 is kept but doesn't close anything). Its beeps
and sounds work: Director plays them itself when OWLCS tells it a card went
in or out.

Status: the card works with OWLCS on a ThinkPad 755C (AIROWL 0.21); PC Card
Director support is tested in the emulator (emu/csemu.py), not yet on hardware.
