# Notes on what is left to for NAT integration

## Inline TODO notes

Search for `LONG TODO` to find in-line notes on things to fix-up. Most have a
message, but those that don't will be explained here.

## Status

Basic NAT is now working, as tested on Qemu. This was tested by enabling NAT on
interface 0, and disabling on interfaces 1 and 2 (see
[configuration.py](examples/firewall/pyfw/configuration.py)). A host on network
0 listens on a port, while a host on network 1 transmits to the port. This shows
that the hosts can successfully communicate when NAT is enabled on interface 0.

What has not been tested is the webserver's ability to enable/disable NAT on
each interface. Specifically [ui_server.py](examples/firewall/ui_server.py) was
not checked explicitly, and it seems that the webserver only shows
enabling/disabling for the *external* interface (interface 0). More thought
needs to be put into this.

Additionally, the testing script [test_nat.py](examples/firewall/test_nat.py)
was not tested, and testing needs to be integrated into our existing testing
infrastructure [autotest.sh](examples/firewall/docker/scripts/autotest.sh). In
fact, our auto-testing may also need to be updated to take into account whether
NAT is enabled.

## Issues

1. It was never determined whether NAT should be enabled/disabled per interface,
   or per protocol per interface. Currently we are storing whether it is enabled
   in each port table on an interface, which would imply that it can be enabled
   per protocol, per interface. However the webserver can only enable/disable on
   an interface level.

   I think it should only be enabled/disabled on an interface level, but then it
   probably doesn't make sense to store enabled in every port table.

2. If NAT is enabled, the receive virtualiser require write permission to the Rx
   DMA region. However currently sDDF net has no way configure this - by default
   it sets the receive virtualiser's permission to read only. For now I have
   hard-coded the permissions to be read-write, but we should instead pass this
   in as a configuration option when instantiating sDDF Ethernet. Before fixing
   this formally, have a chat with Lesley and I to see if we can think of
   something better.

   This branch is pinned to a branch of sDDF which hardcodes this permission
   change, courtney/nat_integration.

3. Fix up the webserver's UI for enabling/disabling NAT,
   [ui_server.py](examples/firewall/ui_server.py).

4. Integrate NAT into auto-testing, and write tests for NAT functionality.

## Future features

1. Support port forwarding. It seems that Harry made a start on this on his
   branch harry/firewall_nat_port_forwarding.
2. Support run-time changes to base_port.
3. Support NAT for transport protocols without ports.
