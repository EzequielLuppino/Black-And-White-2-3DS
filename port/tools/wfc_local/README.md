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

## Running it

```sh
git clone https://github.com/barronwaffles/dwc_network_server_emulator.git server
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
leaves out; keep them, or make new ones and copy the new `wfc-ca.txt`.
