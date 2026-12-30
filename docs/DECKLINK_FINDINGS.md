# Findings on the DeckLink IP HD Optical (archive)

These sections were moved out of [FINDINGS.md](FINDINGS.md) on 2026-12-30, when
VALID moved to Linux and an Intel network card, and keep their numbers. They
record what this one card did in December 2026, on Windows, and what VALID did
about it then. **Do not take a rule or a number from here for another card.**
"What VALID does" means the DeckLink version
(https://github.com/jreynolds67/validanalyzer); most of it has been taken out
of this one.

Until 2026-12-28 a second program often had the card open beside VALID. The
card is not made for that, so some of these faults may have come from it, and
no cause inside the card was ever proven.

## 6.8 DeckLink IP HD Optical: when a picture is copied matters (2026-12-24)

Measured in 1080p59.94 with 16 channels, Desktop Video 16.6, on a PCIe 2.0
x4 slot of a Xeon E5-1650 v3.

**The fault.** With the card sending one stream and receiving two, the
received sound jumps: pieces of it are displaced, by multiples of 32 samples
(416, 448 or back by 32 most often), 140 to 260 times a second, on both inputs.
The pieces do not follow the stream's 6-sample packets, and the packets on the
wire are in order. One input alone is clean. It is not specific to VALID
(CasparCG 162 to 258 a second), to the source, the number of channels, or
SysMain (145 and 140 a second with SysMain disabled).

**The cause.** Scheduled playback copies each picture into the card at a
moment of the driver's choosing. Sending with `DisplayVideoFrameSync`
instead lets the program choose it, and the fault follows that moment: no
jumps when the copy starts 11.7 to 12.9 ms after a frame boundary (but for
one run at 12.5 ms with 0.5 a second), jumps outside. A copy takes about
3.7 ms alone and 4.2 to 5 ms beside two inputs.

**What VALID does.** On an ST 2110 card in 1080p59.94 the generator sends
each picture 12.65 ms into the frame and writes the sound continuously
(`timed_send.cpp`). In the same build with two inputs, scheduled sending
locked 0 of 16 channels in 50 s and timed sending 16 of 16.

**The other formats.** Measured the same way, one output into both inputs, in
1080p50, 1080p29.97, 1080p25, 1080p24, 1080p23.98, 1080i59.94, 1080i50,
720p59.94 and 720p50: no jumps at any moment tried (every millisecond of the
first 20 of the frame, or all of a shorter one). They are timed too, so that
picture, sound and latency are counted alike in every format. There is a
difference: a picture whose copy ends before the next frame boundary leaves at
that boundary, where one sent at 12.65 ms in 1080p59.94 leaves at the second.
Sound leaves at the second boundary after the first of it was written, in
every format. So these formats' sound is started one frame before the first
picture. Started together, the loop read one frame out; started a frame apart,
every start put every sample within one or two of the same place (35 to 38
samples, 0.73 to 0.79 ms). In 1080i59.94 and 1080i50 scheduled sending left two
inputs without a usable reading, as in 1080p59.94; timed, both lock 16 of 16.
With two inputs both read 0.74 to 0.81 ms in 1080i59.94, 1080i50, 1080p50,
1080p59.94 and 720p59.94, with a latency of one frame in each. (That frame is
the card's input's and is taken off since: 6.11.)

**A late picture.** A copy that ends after the boundary makes its picture leave
a frame later, and the card stays that way: the following pictures leave late
too, though they are sent on time, until one is copied within about the first
half of a frame (sent by 4 ms in 1080p59.94, 7 in 1080p50 and 720p59.94, 8 in
720p50, 14 in 1080p29.97 and 1080i59.94, 17 in 1080p25 and 1080i50, 18 in 1080p24
and 1080p23.98). The sound does not move with them, and the time in the QR code
does not either. With the generator sending 1080p50 at 8 ms, one picture held up
by 14 ms left VALID LOCKED at -19.22 ms instead of 0.78, with a latency of 40
instead of 20 ms. The other formats are therefore sent 3 ms into the frame, 5 ms
at the latest: one late picture is followed by one in its place, and the same
test reads 0.78 ms throughout.

1080p59.94 stays at 12.65 ms, since its sound is clean nowhere earlier. Started
from 12.1 ms on, it leaves at the second boundary, at 12.0 ms at the first:
the edge is a copy that ends about 1 ms before the boundary. A copy takes 3.5 ms
at least here, so 12.65 ms is 0.6 ms past it, and a slower copy only adds to
that. Pictures held up by 8, 22 and 38 ms left the reading at 0.79 ms. A PC that
copies in under 3 ms would start on the wrong side; there the moment has to be
measured again.

**The start.** Picture and sound start together, and the loop reads 0.75 to
0.78 ms from one start to the next (one audio sample; ten of ten), and 0.81 once
since. One start in the tests read 0.63 ms, about one 6-sample packet less (6.11), and
kept it while the inputs were reopened, so it comes from the output. Scheduled
playback has done it too. The card reports nothing; starting the output again
restores it.

**What can still break it.** A copy held up beyond the window. Copies of 5.8
to 7.3 ms, about ten a second, tore the sound of an input, which then stayed
about 1 s out of place until the input was reopened; the card reports
nothing. The holder was SysMain's memory work every 15 minutes, and an hour
with SysMain disabled had no jump. Any other heavy program can do the same:
VALID's own test suite beside it brought copies of 16 ms and overflows, so
two inputs leave this PC little room. So VALID counts copies over 5.4 ms.
With two inputs, five of them in a second withhold both inputs' readings
until the copies have been calm for three seconds and the inputs were
reopened, at most once a minute.

**An input that comes back.** When input 2 lost its source and got it back
(a router take), input 1's sound moved by 64 samples and stayed there: it
read LOCKED at -0.565 instead of +0.769 ms, and worse after the next take.
So when the card also sends, an input whose signal comes back is reopened
together with the other, all stopped before any starts, and nothing is read
from either until then (`InputGroup`, `capture.cpp`). A take on one input
therefore interrupts the other's reading for a few seconds too.

**Not covered.** Two different sources in the formats other than 1080p59.94
were not available to test.

## 6.9 DeckLink IP HD Optical: a short break displaces the sound (2026-12-24)

**The fault.** After an input was reopened, now and then every channel read
the same few tens of milliseconds wrong, LOCKED, until something else
restarted the input.

**The cause.** Reopening did not do it. A break of about 5 ms in the incoming
sound stream leaves the card's received sound out of place by another amount
each time (the reading moves by -15 to +48 ms), and the card reports nothing:
no lost signal, no gap in the packet times. When the picture breaks with it, VALID sees the
signal go and reopens the input, which is why the fault looked like the
reopening's.

| what was tried on displaced sound | put right |
|---|---|
| closing and opening the input | 0 of 5 |
| switching the input's sound stream off and on (`IDeckLinkIPFlow`), off for 0 to 500 ms | 35 of 35 |

A sound break of 300 ms or more heals by itself. A break of the picture alone
displaces the sound too, but there reopening the input is enough. After the
stream was switched, the old displaced sound can go on for 2.1 s.

While the input runs, switching its sound stream does not disturb the
picture: ten of ten without a missing frame, the sound silent from about
50 ms to 2.1 s after the switch with its packet times going on, then right.
An input opened after the switch can deliver the old, displaced sound for
those 2.1 s. Ten switches on input 1 moved nothing on input 2, and the card's
NMOS receivers stayed active and unchanged.

**What VALID does.** Every reopen on an ST 2110 card also switches the
input's sound stream off and on, if it carried sound in the last ten seconds
(one that the router has switched off stays off), and leaves the sound out
for the next 3 s (`DeckLinkSource::restart_sound`).

A break in the sound alone gives no sign but the readings, and a real change
of the source looks the same: every LOCKED channel moves by the same amount.
So a move of 0.5 ms or more is shown at once, like any other, and checked
afterwards. When no other move came for 10 s, the sound stream is switched
off and on with the input running (`check_moved`, `check_sound`,
`service.cpp`). The last reading stays on show until the channels are LOCKED
again. A real change is still there then; the card's fault is gone, and the
log says which it was. `/api/status` has `"checking": true` from the move to
the end of the check.

With the generator looped into the card (1080p59.94):

- Before: a displaced value stayed LOCKED (-9.1 ms after a sound break of
  5 ms; 34.2, 35.4 and 40.8 ms after breaks of sound and picture).
- Breaks of the sound alone: shown LOCKED after about 3 s, corrected about
  20 s after the break, 5 of 5 with one input. With both inputs running one
  took 45 s. In a second try slow picture copies tore the sound of both
  inputs (6.8): input 2 read -4.2 instead of 1.1 ms LOCKED and the check
  took that for real. The tear came before the check, and switching the
  sound stream does not cure it.
- Breaks of sound and picture: corrected by the reopen, never shown, 9 of 9.
- Real changes (the generator's offset): 7 of 7 showed and stayed. They took
  8 to 20 s to show, and 8 to 17 s in the build without the check, against 3 s
  for a shift by the card. The rest is the generator's: it computes the new
  sound first and starts it at the end of its 4 s cycle. In the three slowest
  the card also lost one frame's sound 7 to 9 s after the change was sent,
  and the reader started over (10 s); not looked into yet.
- With 12 threads of load the analysis lags: one break was corrected 140 s
  after it.

**The price.** The card's fault is on show for about 20 s before it is
corrected. During a check (about 8 s) the page holds the last reading, and the meters
and Listen are silent for 2 s of it.

**Not known.** What makes such a break in practice: one came about while the
PC was very busy. An input that opens with its sound already displaced and
does not lose its signal has nothing to compare with; the reopen after every
start covers it.

## 6.10 DeckLink IP HD Optical: sound out of place from the launch (2026-12-24)

Twice in one day the loop read a wrong value, LOCKED on all 16 channels, from
the first reading on. The card reported nothing either time.

**After a PC start: -13.50 ms instead of +0.77.** VALID started 43 s after
Windows did, while the PC was still busy (734 pictures dropped as the reader
fell behind). The reopen two seconds after the start did not help. Taking
the input's route away and making it again brought back +0.76, so the sound
was displaced on the receiving side.

**29.05 ms instead of 0.77, on the sending side.** Seen after an afternoon of
starts in several formats. It stayed through seven new starts of VALID, with timed
and scheduled sending alike, through reopened inputs and new routes; both
inputs read it, while a plant source on the same input read its usual 1.08.
A picture and sound test outside VALID measured the same displacement. One
run of the output in 1080i59.94 cleared it.

**The trigger is not known.** About 45 starts did not bring it back: after
format changes, eight idle minutes, VALID killed while sending, routes made
while sending, and sound torn on purpose. The cure of the second is one
observation.

**What VALID does at every launch.** It waits until the PC has been up for
two minutes. On an ST 2110 card the output first sends a second of black and
silence in another format. The inputs are reopened after two seconds of
signal and once more a minute after the launch, each time with their sound
stream switched off and on (6.9), which would also have cured the first of
the two. Nothing is LOCKED during a reopen. The page keeps its booting screen
until the readings are back after the second one: once in 11 launches with two
inputs both read -0.55 ms LOCKED until then (2026-12-25).

## 6.11 DeckLink IP HD Optical: what it reads by itself (2026-12-23)

Desktop Video 16.6, the generator looped from the card's output to its input
as an ST 2110 stream, unless it says otherwise.

**Lip sync.** The loop does not read zero. With timed sending it reads 0.73
to 0.79 ms in every format (6.8). With scheduled sending it read the same but
for 1080p29.97, about -0.2 ms.

All of it is in the sound; the picture has none. Packet captures at
1080p59.94 (2026-12-25) split it: 0.64 ms comes from the card's input, 0.14 ms
from its output, and VALID's own reading adds -0.01. The input's share was
0.64 ms, within 0.04, in 720p59.94 and 1080i59.94 too, and on a source off house
timing; the output's was 0.13 to 0.15 by format. No correction is applied,
and `K_cal` has not been stored.

It is steady: 11 starts of the output, 20 of the input, 11 of VALID and 39 in
a test program all read 0.75 to 0.83 ms. The start that is one packet
(0.125 ms) lower was seen twice in all (0.63 and 0.67); what brings it about
is not known. A PC switched off and on has not been tried.

**Latency.** The picture comes back one whole frame and about 2.4 ms after
it left, in every format tried. The card's low-latency setting does not
change it. The 2.4 ms is mostly the handover to the PC. The extra frame is the
input's: in packet captures of the card's output the event picture's frame
starts on the network at the QR's T, within 0.04 ms, in 1080p59.94,
1080p29.97, 720p59.94 and 1080i59.94. VALID takes both off (`first_line_ns()`), so the loop reads
about 0. The card stamps pictures on its own frame boundary, so Latency moves
in whole frames there.

**Sources off house timing (2026-12-25).** The loop was sent through a format
converter whose vertical reference offset moves the picture within the frame,
at 1080p59.94. Packet captures of the converter's output gave the real delay
at offset 0 and 562 lines; at 281 and 843 it is calculated.

| offset | picture delay | Latency | lip sync expected | lip sync read |
|---|---|---|---|---|
| 0 | 16.62 ms | 16.55 to 16.78 ms | -15.21 ms | -15.19 to -15.21 ms |
| 281 lines | 4.15 ms | -0.06 ms | -2.69 ms | -2.69 ms |
| 562 lines | 8.31 ms | -0.06 to 0.11 ms | -6.86 ms | -6.87 ms |
| 843 lines | 12.5 ms | 0.06 ms | -11.03 ms | -11.04 to -11.11 ms |

Lip sync is right everywhere. Latency is low by the time from the last frame
boundary to the picture's start, up to one frame. The converter's 1080i59.94
output read one field low even at offset 0, because its first field starts
half a frame off the grid. The time from stamp to callback, the stream times
and the sound sample counts are the same as for a source on house timing, so
VALID can neither correct this nor warn.

The step-by-step timing is in "DeckLink IP card: timing and latency reference"
(https://claude.ai/artifact/1ZAMSiyc3Ryfxyhngi9vSW).

**The stamps on its own output are old.** The RTP timestamps the card puts on
the streams it sends were 4.077 s behind PTP, on picture and sound alike, and
not on the frame grid, though the packets leave on time. Starting VALID again
or changing the format does not cure it, and the SDK has no setting for it.
VALID does not use them, but a receiver that goes by timestamps may have
trouble with this output, and so, it seems, has the card itself (6.22). Since
VALID switches the output on itself they have been right (6.23).

**No RTP timestamps.** The SDK offers them for each frame, but the card
refuses: `E_NOTIMPL` on the input and `E_FAIL` on the output, on every
frame, in a small program without VALID too. The counter of dropped network
packets, the PTP margin of error and the count of lost PTP locks are not
implemented either; the card reports only that PTP is locked. So transport
timing cannot be measured on this card, the QR code's time comes from NTP, and
VALID cannot see a packet lost on the way in. The code uses the timestamps if
a driver ever gives them.

**A start is not always clean.** An input opened while its signal is still
settling keeps picture and sound a wrong distance apart until it is opened
again: 17.5 to 58 ms seen. A picture interrupted while the input runs does
the same in whole frames (16.7, 33.4 and 50.4 ms). Neither gives a sign.
VALID reopens the input after each (spec §5.2).

**Not known.**
- Loop readings of 5.4, 7.1 and -10.6 ms after quick source changes on
  2026-12-23. Turning the card's outputs off and on cured it. They were seen
  before the displaced sound of 6.9 was understood, and could not be repeated.
- At some openings one group of channels sat one sample (0.02 ms) from the
  others for the whole run, seen in a test program. That is within reach of
  the coherence column, which shows 0.01 samples.

## 6.12 DeckLink IP HD Optical: repeated and lost sound (2026-12-23)

**One packet in about 3000 is an old one.** Two to three times a second the
card delivers, on all channels, the 6 samples (0.125 ms) from exactly 3072
samples (64 ms) before in place of the right ones. The samples on both sides
are right. It happened with every ST 2110-30 sender that carried usable
sound, replay servers and a sync generator among them, idle PC or busy, and
with 2, 8 or 16 channels captured. It does not happen on the card's own
loop. The switch port counted no errors or drops. The card is the likely
cause, but that is not proven.

It upset the tone and gap fits: on one source 4 channels never locked. The
packets were found and redrawn before the measurement, after which all 16
did, with 216 repairs in 80 s.

**A late callback loses a frame of sound.** When the PC is busy the SDK's
callback can run late. The next one follows about 1 ms later with a picture
and no sound, and that sound (800 or 801 samples) never comes. A small
program without VALID shows it too. The callback thread now runs at the
highest priority on Windows: 7 losses in 60 s of heavy load became none on a
plant source, and 1 stayed 1 on the loop. An overloaded PC can still do it; 6.13 says
what VALID does then.

## 6.13 DeckLink IP HD Optical: a picture without its sound (2026-12-25)

With two 1080p59.94 inputs and the output running, the card now and then
hands over a picture without a sound packet, and that sound never comes: 10
times in 21 minutes, nine of them one picture's 800 or 801 samples, once two pictures'
1602. The next packet is in its right place. The driver's callback was on
time in each case, and only one input was affected at a time.

A gap in the packet times restarted the measurement, so an input lost its
readings for about ten seconds each time. VALID now puts silence in the gap
(two pictures at most, three times a minute) and goes on. Nothing is timed
on an edge within 50 ms of it. With pieces taken out at random places in the
signal, every remaining VALID and BLITS reading was the same as with the
sound whole, to 0.0001 ms, and all channels stayed LOCKED. A change of the
source or the card's own displacement (6.9) at the same moment still shows.

The count is on the page (Settings, Status: Missing audio filled) and in the
log (`audio_filled`).

## 6.14 DeckLink IP HD Optical: the source changes its format (2026-12-25)

A format converter feeding input 2 was switched by hand between 1080p59.94,
1080i59.94 and 720p59.94.

**The card is not told.** The card takes a stream for what its description
(SDP) says. When the sender changes its format and the receiver is not given
the new description, the card reports nothing and writes each line where the
old description puts it. In a 1080p input, 720p lies in the top left corner
and 1080i in the top half (its packets number the lines of a field 0 to 539);
the rest of the frame keeps old pictures. No channel was LOCKED in the 4.5
minutes this lasted. The QR code could still be read, so Latency showed a
number. Back in 1080p59.94 the input read right again by itself.

**The card is told.** It reports the new format and delivers no picture until
the input is opened in it. VALID used to log that and wait.

**What VALID does now.** A reported format is followed: after half a second
the input is opened in it, a reader with that format's profile and `K_cal`
takes over, and once the picture is steady all inputs are reopened together,
for the reason in 6.8. So the other input loses its reading too, once. A
format the card refuses, or VALID does not know, is logged and the input
stays as it was. A format without a VALID profile (the 24 to 30 Hz ones) is
shown but not timed.

A picture in the wrong frame is found from the test signal itself
(`raster_check.hpp`). The flash draws a line across the whole picture at half
height; at row 360, ending at column 1280, it is 720p in a 1080 frame, at row
270 it is 1080i. After two flashes that agree, the page says
FORMAT_MISMATCH and what to do, the measurement starts again, and Latency and
Content are withheld.

**On the card** (about 20 changes, 6 starts). A new description is followed in
3 to 4 s, and 16 channels are LOCKED again after 30 to 32 s at the usual
value; the other input is interrupted once and returns to its value. An input
that starts on a source already in another format follows it in about 3 s.
With a wrong description FORMAT_MISMATCH names the right format 8 to 10 s
after the input is opened, nothing is LOCKED, and it goes 3 to 4 s after the
right description. A 1080i input given a progressive picture gets none from
the card: no input.

**Not covered.** A source at half the picture rate in the same raster does not
show in the picture. Simulated with every picture repeated, 1080p29.97 in a
1080p59.94 input locks 8.3 ms away. On the card nothing was LOCKED in 55 s
(34 s the longest stretch without a reset), but there is no warning either.
A signal without the flash line is not judged. Two inputs on one multicast
with different descriptions disturb each other: the rightly described one said
FORMAT_MISMATCH too. Give both the same description.

## 6.16 DeckLink IP HD Optical: sound that slips by about a second (2026-12-25)

Seen twice, on input 2, while input 1 had no signal and the inputs' sound
streams were switched off and on often. All 16 channels moved by whole blocks
of 64 samples, then jumped by about 981 ms and read that, LOCKED, for some 40 s,
until the input was reopened. The card reported nothing. Switching the sound
stream (6.9) does not cure this one. What brings it about is not known: later
runs with the other input dark were clean.

The first time, the 981 ms came with the switch that was to check the move
before it (6.9), and the check believed what it read. So now:

- After the switch only the value from before the move or the one after it
  counts (within 0.5 ms). At any other nothing is LOCKED and the inputs are
  reopened, once a minute at most. What is read after that is believed, unless
  it is whole blocks away (6.19).
- A move of all channels by whole blocks of 64 samples (1.33 ms, to within 1.5
  samples, see 6.19) is not LOCKED either, and the inputs are reopened at once, unless
  that was done in the last minute; then it is checked as in 6.9. About one
  real change in 20 looks like that, 4 ms among them, and is LOCKED some 15 s
  later than others.

A move that falls inside the short silence that marks the event was not noticed
at all until now, in 6.9's check either: half the channels are timed by the end
of the silence and half by its start, so the halves step one cycle apart. A step
of some channels is now held against the next cycle once more
(`valid/common_move.hpp`).

The mock card can do both (`MockCard::misplace_restart`, `displace_sound`). On
the card (four minutes with two inputs, changed offsets, and 20 switches of the
sound stream with input 1 dark) none of 6,314 LOCKED values was near a second
off, but the fault itself did not occur, so the new checks have not met it yet.

## 6.19 DeckLink IP HD Optical: slips that 6.16 missed (2026-12-25)

An audit of the logs from the card found three ways in which displaced sound was
still LOCKED.

**A slip of one block, called real.** The sound had moved by exactly 64 samples,
but the picture's reading moved by 6 samples in the same cycle, so the
difference between the two was no whole block. On that source the picture's
reading wobbled by more than a sample in one cycle of four. The sound is now
held against its own mark from the cycle before, less the test signal's cycle,
unless picture and sound jumped together. Two slips in the logs that went to
the slow check are found this way, and so is one in which some channels moved
by another amount than the rest: three channels of four must agree, and none may
have stood still. The tolerance is 1.5 samples, as the 981 ms jump was a sample
more than whole blocks.

**Sound in pieces.** For two minutes the channels stepped again and again, each
by another amount (-3 to +4.3 ms), LOCKED all along. No rule looked at that, as
the channels did not move together. Now, when two channels or pairs step again
within four cycles, at the same time but by different amounts, nothing is LOCKED
until they are steady. With three such, or two that go on, the inputs are
reopened as well, once in ten minutes at most: a source that is itself so would
otherwise have them reopened for ever. Someone who adjusts one channel or pair
after the other, or all of them once, is not affected.

**A reopen that comes back a block out.** Seen once in 11 launches (-0.55 ms
instead of +0.77). The values from before a reopen are now kept and the first
LOCKED ones after it are held against them. When all are away by the same whole
number of blocks, the inputs are reopened once more at once, and what is read
then is believed. There is no second reopen when the value is the one that led
to the first (a real change by whole blocks) or when the QR code is another
source's.

The rules were tried on the logs from the card: every slip in them is found, and
nothing is reported in the clean stretches. The faults have not come back on the
card since, so its cure is proven on the mock card only.

Not covered, as they have never been seen: pictures that arrive a frame or two
late without a loss of signal, sound that creeps by less than 0.5 ms per cycle,
and half of the channels moving by a block while the others stand still. They
look like changes of the source.

## 6.20 Old rows in the picture: the check on the card (2026-12-25)

The fault and its fix are in [FINDINGS.md](FINDINGS.md) 6.20.

On the card, the same plant source on input 2: with the fix all 226 turns in
15 minutes read 1.097 to 1.117 ms. In 14 undisturbed minutes without it,
soon after, 54 of 210 turns read below 1.05 ms, down to 0.92. The loop reads
0.77 ms with both.

## 6.21 DeckLink IP HD Optical: the other input joins the same stream (2026-12-25)

**What was seen.** With two inputs running, input 1 was switched to the stream
that input 2 already received. VALID reopened both, as after every loss of
signal (6.8), and input 2 came back LOCKED on all channels at a wrong value:
-9.6 to +46 ms, in all 19 cases that gave a reading. Three more gave none. It
stayed until the next reopen. Input 1 was right each time, and so were both
when input 2 joined input 1's stream (5 of 5) or when input 1 went to a stream
of its own.

**Cause.** The card's; why it happens is not known. The reopen does switch each
input's sound stream off and on (6.9), but with the inputs closed, and that does
not put this sound back. One more switch with the input running does: 9 of 9.

**What VALID does now.**
1. In a reopen, an input whose own signal never went, beside one whose signal
   did, has its sound stream switched off and on once more 3 s after the start,
   before any of its sound counts. The sound counts 3 s after that. So its
   reading comes back about 3 s later than before; there is no extra reopen.
2. When all channels of such an input come back away from their value before the
   reopen by the same amount, and not by whole blocks (6.19), nothing is LOCKED
   until one more switch of the sound has shown whether the move is real. When
   that switch leaves the sound at a third place, the inputs are reopened once
   more, a minute after the last such reopen at the soonest, and what is read
   then is believed, as in 6.19.

**On the card.** Two inputs at 1080p59.94, with VALID's own output and a plant
source, 98 minutes:

| case | times | wrong |
|---|---|---|
| input 1 joins input 2's stream | 16 | 0 |
| input 2 joins input 1's stream | 6 | 0 |
| both change to the same stream at once | 12 | 0 |
| VALID started with both on the same stream | 3 | 0 |
| both left alone on the same stream | 15 min | 0 |

In the first hour, which holds all but the starts, 19 520 channel readings were
LOCKED. Every one was at the value of one of the two sources, and at the right
one at the end of every step; for up to 3 s after a switch the old value can
still be shown.

The second step was not needed there. It was in the tests of 6.22, three times,
each after VALID had reopened both inputs because of a sound out of place. One
input had stayed on its own stream: +35.40 ms became +0.78 ms, and nothing was
LOCKED at the wrong value. The other two were an input with a plant source's
picture and our output's sound, and the next part of the test began before they
had settled. In one of them the second switch did put the sound at a third
place. That the reopens then end is shown on the mock card only.

## 6.22 DeckLink IP HD Optical: sound from one source, picture from another (2026-12-25)

An input can take its picture from one sender and its sound from another. Two
sources that both send VALID are then as far apart as their cycles happen to
be, so the reading is large and right. To test it, both inputs were crossed at
the same moment: the distance between the sources drops out, and the two
readings must add up to what they add up to uncrossed.

| sources crossed | distance | sum expected | sum read |
|---|---|---|---|
| two plant sources | 1.69 s, 1.60 s | 2.23 ms | 2.20 to 2.23 ms |
| this card's own output and a plant source | 0.92 s | 1.87 ms | 83.7, 73.7, 72.7 ms |

**Two plant sources are right,** in all five crossings, and so is each input
after it is put back. Offsets past 1.6 s are shown as RANGE_WARNING, not LOCKED.

**The card's own output is not,** when it is mixed with another source. The
sums show that without knowing the distance. With the distance taken from each
source received whole, our picture with the plant's sound read about 45 ms late,
the same every time and on both inputs. The plant's picture with our sound read
roughly 16 to 37 ms late, another amount from time to time, and in 5 of 16 tries
the card gave no sound at all. How the error splits between the two is
approximate: the distance is known to a few milliseconds at best. All readings
were right again once picture and sound came from the same source, and an input
that stayed on one source kept its value.

**Cause.** Not proven. The likely one is that this output's RTP timestamps are
about 4 s old (6.11): the card seems to place the sound against the picture by
them, in a buffer of 64 ms (6.12). VALID cannot see the timestamps, so it can
neither correct this nor warn.

**So:** do not judge a sound by the picture of VALID's own output on this card,
or the other way round. (This was measured with timestamps 4 s old, see 6.23.)
Both plant sources tried were of the same make; others
have not been tried.

## 6.23 DeckLink IP HD Optical: a restart of Windows (2026-12-26)

**What the card forgets.** After a restart of Windows its output streams are
off and nothing is connected to its inputs. It shows that nowhere but on its
own NMOS page (`master_enable` false for every sender and receiver, no
description at the receivers). The SDK takes the pictures as if all was well:
VALID counted 34,000 as sent on time while nothing reached the network, and a
receiver came back the moment `IDeckLinkIPFlow::Enable` was called for the
output, without a new route. Starting only VALID again loses nothing. A test
program had switched the streams on at every start until then, which hid this.

**What VALID does.** It switches the picture and sound streams of its output on
at every start (`Output::switch_on`), and says so on the page if the card
refuses. What each input is connected to is kept in `input_routes.json`
(`RouteFile`), and connected again when an input is opened with nothing in its
place (`Input::remember`). An input that has a route is never touched. The
card's own output has new RTP source numbers after a restart, so its present
description is used, not the one kept.

| | without | with, five times |
|---|---|---|
| card before VALID opens it | all off, no route | all off, no route (read in three of the five) |
| output on the network | no, until switched on by hand | yes |
| input | no signal | 16 channels LOCKED at 0.748 to 0.781 ms, 204 to 205 s after Windows started |

The last of the five had both inputs on, the first on the card's own output and
the second on a plant source. Each got its own route back: 0.777 and 1.125 ms,
16 channels each. The recorder began too late in the last two to see the card
before VALID opened it; the times there are from VALID's own log. No picture of the output was missed in any of them. The card's
output showed its last picture when idle in the first three and black in the
last two; that makes no difference.

**Ten starts of VALID alone, both inputs on.** All ten kept both routes. All 16
channels of each input were LOCKED 32 to 36 s after the start, and again after
82 to 86 s, when the inputs have been reopened once more (6.10). The last value
of each start was 0.785 to 0.823 ms on the first input and 1.108 to 1.144 ms on
the second. No picture was missed, and none was sent more than 0.15 ms late.

**A route the router took away comes back too.** Disconnecting a receiver over
NMOS leaves the description in the card, and no call says whether a stream is
on. So VALID cannot tell an input that was disconnected on purpose, and after a
restart of Windows it connects that one as well. A start of VALID alone leaves
it disconnected.

**The age of the output's timestamps (6.11) went with it.** An analyzer read
4.077 s before the first restart and 1.081 s after it, when the output was
switched on by hand ten minutes after VALID had begun to send. After all
five restarts in which VALID switched it on while opening the card, it read
0.6 ms for the picture and 0 to -0.02 ms for the sound. Starting only
VALID did not change the 1.081 s, and switching the output off and on for a
second while it sends did not change the 0.6 ms. It may be set when the output is first switched on
after a start of Windows; that is a guess.

**A start of VALID alone makes the analyzer's highest picture value jump.** It
was 0.622 ms before the ten starts, and 34, 434 and 517 ms when it was read
during them, each time with a new start in between. The lowest value stayed at
0.611 ms and the sound did not jump. VALID counted nothing late while it was
running. The card shows its idle picture while VALID is closed, so a few
pictures may be off where one takes over from the other; that is a guess, and
the highest value over a long run without a start has not been read yet.

**A change in Desktop Video Setup while VALID runs.** When the idle picture was
changed there, the card reported the input as not connected for 29 s. The
picture and sound kept coming and all 16 channels stayed LOCKED.

**Not known:** a cold start with the power off, and whether mixed sources
(6.22) read right now that the timestamps are.
