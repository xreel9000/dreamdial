# Supported phone adapters (ATA)

A phone adapter lets a Dreamcast call DreamDial over your home network, without a modem on the PC
or a line voltage inducer.

| Adapter | Phone jacks | Setup | Tested on a real one |
|---|---|---|---|
| **Cisco SPA112** (recommended) | 2 | Automatic | **Yes** |
| Cisco SPA122 | 2 | Automatic, once unlocked (see below) | Not yet |
| Cisco ATA 191 (multiplatform firmware only) | 2 | Automatic, once HTTP is on (see below) | Not yet |
| Cisco ATA 192 (multiplatform firmware only) | 2 | Automatic, once unlocked (see below) | Not yet |
| Linksys PAP2T | 2 | Automatic | Not yet |
| Linksys / Cisco SPA2102 | 2 | Automatic, once unlocked (see below) | Not yet |
| Linksys / Cisco SPA3102 | 1 | Automatic, once unlocked (see below) | Not yet |
| Grandstream HT801 V2 | 1 | Automatic | Not yet |
| Grandstream HT802 V2 | 2 | Automatic | Not yet |
| Grandstream HT812 V2, HT814 V2, HT818 V2 | 2, 4, 8 (use 1 or 2) | Automatic, see below | Not yet |
| Obihai / Polycom OBi200 | 1 | Automatic, see below | Not yet |
| Obihai / Polycom OBi202 | 2 | Automatic, once unlocked (see below) | Not yet |
| Older Grandstream HT80x, HT81x | varies | By hand, with the guide in the app | Not yet |
| Any other adapter with SIP | varies | By hand, with the guide in the app | Not yet |

"Not yet" means the setup follows the maker's documentation, but nobody has reported trying it.
If you have one of these, please tell us how it went.

## Before you buy a used one

- **It must not be locked to a phone company.** You need to be able to log in as the administrator
  and send its calls to your own PC.
- **Check that it can be reset to factory settings** and that it comes with its power supply.
- **ATA 191 and ATA 192:** only the multiplatform (MPP) firmware works. The other version is made
  for Cisco's own phone system.

## Adapters with two network jacks

The SPA122, ATA 192, SPA2102, SPA3102 and OBi202 are also small routers. Their settings page is
normally closed on the Internet jack until it is turned on once. **Find my adapter** says when it's
locked, and **Unlock and set up** shows the steps for your model:

1. Connect a PC to the adapter's LAN jack (Ethernet on some models). DreamDial unlocks an OBi202
   by itself. For the others, open the settings page in a browser:
   - **SPA122, ATA 192:** open `192.168.15.1` and change the factory password first. Then, in
     Administration > Management > Web Access Management, turn on Remote Management with HTTP and
     port 80.
   - **SPA2102, SPA3102:** open `192.168.0.1`. In Router > WAN Setup, set Enable WAN Web Server to
     yes, with port 80.
2. Connect the PC to the home router again. The adapter's Internet jack stays on the router.

On an SPA2102 or SPA3102, a phone plugged into the adapter works too, without moving a cable: dial
`****`, then `7932#`, then `1`.

Don't connect the adapter's LAN jack to the home router.

## ATA 191 and ATA 192

DreamDial needs their settings page over HTTP, and they normally only allow HTTPS. In
Administration > Management > Web Access Management, choose HTTP with port 80.

## HT812 V2, HT814 V2 and HT818 V2

- Plug the Dreamcast into phone jack 1 or 2. DreamDial uses Profile 1 for jack 1 and Profile 2 for
  jack 2, so other jacks set to the same profile change too.
- Connect the adapter's Internet (WAN) jack, NET1, to the home router. If its page doesn't open, dial `***`
  on a phone plugged into it, then `12`, then `9`, and restart the adapter.

## OBi200 and OBi202

- **Reset a used one first.** Units sold as Google Voice adapters may still have an old account,
  and DreamDial won't change an adapter that is in use.
- **The OBi202's web page is closed on its Internet jack at first.** To open it, connect a PC to
  the OBi202's LAN jack, go to `192.168.10.1`, log in, and turn on `AccessFromWAN` in the device
  administration settings. Then connect the adapter to your network through its Internet jack.
- **Echo cancelling can only be turned off for one call at a time.** This may limit the speed or
  drop calls. Newer firmware has a "Modem Call" code for it: have the Dreamcast dial `*01,,`
  before the number, for example `*01,,1111111` (any number works after it, and the star is
  needed). We don't know yet if this works from a Dreamcast.
