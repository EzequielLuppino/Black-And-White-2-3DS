# A Nintendo WFC server of your own

The game's online features (Mystery Gift over the internet, the GTS, Wi-Fi battles) talk to Nintendo Wi-Fi
Connection's servers, which closed in 2014. Community services such as Kaeru WFC replace them, and the port uses
Kaeru's by default. This folder runs one on your own computer instead: for testing, or when the public services are
down.

It puts together:

- [dwc_network_server_emulator](https://github.com/barronwaffles/dwc_network_server_emulator), the community's
  open-source server (login, game stats, downloads, GameSpy's matchmaking), in a Python 2 container (`Containerfile`);
- `wfc_local.py`, the parts that project leaves to the machine it runs on, with no administrator rights needed:
  - a DNS server that sends Nintendo's and GameSpy's names to your computer;
  - the connection test's answer;
  - the HTTPS front, in SSL 3.0 with RC4, the only kind the DS speaks (today's OpenSSL can't serve it);
  - a certificate authority of its own and a server certificate: the port trusts the authority from `wfc-ca.txt`.
  - the Pokemon validation server's answer, signed with a key of its own: Random Matchup checks the other player's
    team with it, and the port reads it from the same `wfc-ca.txt` (its `pkv` line).

## Running it

```sh
git clone https://github.com/barronwaffles/dwc_network_server_emulator.git server
git -C server apply ../natneg-preinit.patch               # Black 2 and White 2's battles: see below
podman build -t bw2-wfc-server -f Containerfile .        # (or docker)
podman run -d --name bw2-wfc --network host -v "$PWD/server:/srv:Z" bw2-wfc-server
python3 wfc_local.py run                                  # makes the certificates the first time
```

It prints what to put in the game's `settings.txt` on the SD card, for example:

```
wfc_dns 192.168.1.32
wfc_port_shift 10000
```

and copy `state/wfc-ca.txt` to the game's folder (`sdmc:/3ds/Black-And-White-2-3DS/`). The DNS, HTTP and HTTPS fronts
listen on 10053, 10080 and 10443 (53, 80 and 443 plus the shift); the port sends the game's connections to your
computer's low ports there. The emulator's own servers listen on 27900 and up, which need no shift. Your firewall
must let those ports in from the network (Fedora's workstation zone does: 1025 and up).

To go back to Kaeru WFC: `wfc_dns 178.62.43.212` and `wfc_port_shift 0`.

## Mystery Gift

The emulator's download server has the Black and White gifts (`server/dlc/IRAO`), which Black 2 and White 2 receive
too, and gives one a day, by the console's date. Your computer's keys and certificates stay in `state/`, which git
leaves out; keep them, or make new ones and copy the new `wfc-ca.txt`. A `wfc-ca.txt` made before the validation
key (no `pkv` line) still works for everything but Random Matchup: run `wfc_local.py run` once and copy it again.

## The emulator's NAT negotiation for Black 2 and White 2

`natneg-preinit.patch` changes how the emulator pairs the two games of a Random Matchup or a Wi-Fi battle. The two
first send a "pre-init" packet, which only these games use. It holds the matchup's cookie, shared by the two, and each
game's own random client ID. The emulator paired the games by that last field, which is never the same for the two, so
neither ever passed this step: the game kept searching for an opponent. With the patch they meet by the cookie.

## Testing two games against each other

Random Matchup needs two games with different MAC addresses: the port makes each machine's from its console-unique
hash, so a 3DS and an emulator differ. Debug builds (`PORT_DEBUG=1`) read these from `env.txt` for testing:

- `PORT_RTC_MINUTES=N`: the DS's clock N minutes ahead of the 3DS's. After a lost connection the game makes the player
  wait an hour before the next Random Matchup; on an emulator, raise N by 60 for each try.
- `PORT_NET_TRACE=1`: each UDP packet the game sends and receives in the log, its first 48 bytes.
