# The network card (Intel E830)

VALID drives the card itself, by way of DPDK and Intel's Media Transport Library
(MTL). Linux gives the card's ports up: it no longer lists them, and the web page and
remote access need a port of the computer's own.

**Nothing here has been tried on a card yet.** See "What only the card can show".

## Setting it up

1. In the BIOS: VT-d on. Above 4G decoding, if there is such a setting, on.
2. Ubuntu's kernel setting for it, then restart the computer:

   ```sh
   echo 'GRUB_CMDLINE_LINUX_DEFAULT="$GRUB_CMDLINE_LINUX_DEFAULT intel_iommu=on iommu=pt"' | sudo tee /etc/default/grub.d/99-valid.cfg
   sudo update-grub
   ```
   (`amd_iommu` is on by itself.) `ls /sys/kernel/iommu_groups` must list numbers.
3. The card's own firmware, and its package `ice.pkg`, must fit the driver. DPDK 26.07
   was tried by its makers with firmware 2.10 and package 1.3.59 on the E830.
   Ubuntu's package is in `/lib/firmware/intel/ice/ddp`.
4. The libraries and VALID, on this computer: the commands are at the top of
   [build.sh](build.sh).
5. The configuration, with the ports' PCI addresses (`lspci -D | grep Ethernet`). A name
   such as `ens1f0` is only good until VALID has the port:

   ```json
   "inputs": [ { "type": "st2110", "device": "card", "format": "1080p59.94", "channels": 16 } ],
   "output": { "type": "st2110", "device": "card", "format": "1080p59.94" },
   "network": {
     "interfaces": [ { "name": "0000:3b:00.0", "ip": "192.0.2.11", "mask": "255.255.255.0", "gateway": "192.0.2.1" } ],
     "ptp": { "domain": 0 },
     "card": { "cores": [2, 3, 4] }
   }
   ```
   Then `sudo deploy/linux/install.sh --config my.json`. Before each start the service
   runs [ports.sh](ports.sh), which hands the ports over and sets memory aside. It
   refuses a port that Linux is using.

If the card can't be opened the page says why, and VALID starts again every minute, or
as soon as other interfaces are saved on the page. While it runs, changed interfaces
count from the next start; everything else on the page counts at once.

`sudo /opt/valid/card/ports.sh --release` gives the ports back to Linux (stop VALID first).

## Settings: `"network": {"card": {...}}`

All of these are first guesses, to be settled by what the card shows.

| Setting | Default | What |
|---|---|---|
| `cores` | any | Processors for the packets, two at least. The first is hardly used, the others are busy all the time; the analysis stays off them. An input's analysis needs up to one more each. |
| `fec` | `none` | Error correction of the link: `none`, `rs`, `base-r`, or `driver` for the driver's choice. Both ends must have the same. |
| `pacing` | `auto` | Who times the packets sent: `rate` (the card's rate limiter), `launch time` (the card, each packet at its time), `processor`. |
| `lead_ms` | 150 | From the output's start to its first picture. |
| `late_us` | 2000 | A picture that has not left so long after its time is over counts as late. |
| `restart_us` | 1000 | The output starts again, picture and sound together, when the card's clock is set by more than this. |
| `outlier_us` | 1 | A PTP measurement off by less is never left out. |
| `ptp_timeout_intervals`, `ptp_timeout_least_s` | 3, 0.5 | A grandmaster that has said nothing for so many of its announce intervals, and for at least so long, is left. |
| `ptp_proof`, `ptp_no_time_s`, `ptp_shun_s` | 2, 5, 60 | Announcements heard before a grandmaster counts; how long one may announce but give no time; how long it is then passed over, twice as long each time. |
| `receive_ring`, `send_ring` | the library's | Packets the card may hold for a stream. |
| `log` | `warning` | What the library writes to the journal: `error` to `debug`. |

## The clock

VALID follows the best grandmaster by the standard's own comparison (IEEE 1588-2008,
9.3.4) and goes to the next best when it falls silent, says it is no longer
good, or announces without giving time. In between, the clock runs on at the rate it
had. If the new one's time is another, the output starts again and the inputs are
measured afresh; the change is in the events. PTP is heard on red alone. If red
fails, the clock runs on by itself while picture and sound continue on blue.

## Our changes to the libraries

[mtl.patch](mtl.patch), on MTL 386003e:

- The application chooses the grandmaster. As it comes, MTL follows the first it hears
  for good, and takes answers from others for its own.
- While the grandmaster is silent the clock keeps its last rate. As it comes, it is
  moved on by the last correction over and over.
- The domain counts, one-step grandmasters work, small errors are never taken for
  outliers, and the rate is not worked out from a first step.
- What the clock was off by, and each packet's own arrival time, are given to VALID.
- The link's error correction can be set.
- With one path, sound packets that overtook each other are kept.

[dpdk-fec.patch](dpdk-fec.patch), on DPDK 26.07 and MTL's own patches to it: the E830's
driver refuses "no error correction"; with this it can be set, in the way Linux's driver does.

## Trying it without a card

`cpp/tests/card_cable.sh up` (as root) joins two network ports made of software. With
the libraries built, `ctest -R card_` then runs input, output, clock and `valid run`
itself over them, with a simulated grandmaster: pictures and sound to the last bit,
timecode packets to the byte, readings equal to those without a network, and the
change to another grandmaster. 1080p59.94 needs more than a machine of four processors
can send this way, so those tests use 720p59.94, 1080p29.97 and 1080i59.94.

## What only the card can show

- That it can be opened at all with these libraries, `none` as error correction, and VALID's user.
- Whether it stamps every packet that arrives, and how exactly.
- How close its clock stays to the grandmaster.
- The spacing of the packets sent, and which `pacing` does it best. MTL's makers saw the
  E830 send packets of 1132 to 1262 bytes up to 10 µs early; `GPM` packing makes such
  packets, `BPM`, the default, does not.
- That the card sorts the streams to their queues, for four inputs on two paths.
- Lost packets and processor load with real traffic, and from that `cores`, the rings and the huge pages.
- Whether the output can be heard back on the same port. Most switches don't send a
  stream back to the port it came from, so the loop may need both ports.
