# Copyright 2025, UNSW
# SPDX-License-Identifier: BSD-2-Clause

from microdot import Microdot, Response
import lions_firewall


############ Network Constants ############

EthHWAddrLen = 6
IPAddrLen = 4
maxIpDigit = 255
maxPortNum = 65535
maxSubnetMask = 32

############ System Constants and Errors ############

OSErrOkay = 0
OSErrInvalidInterface = 1
OSErrInvalidProtocol = 2
OSErrInvalidRouteID = 3
OSErrInvalidRuleID = 4
OSErrInvalidRouteArgs = 5
OSErrDuplicate = 6
OSErrClash = 7
OSErrInvalidArguments = 8
OSErrInvalidRouteNum = 9
OSErrInvalidRuleNum = 10
OSErrOutOfMemory = 11
OSErrInternalError = 12
OSErrUnsupportedAction = 13
OSErrInvalidInput = 14
OSErrNoDhcpServer = 15
OSErrInvalidLeaseNum = 16

OSErrStrings = [
    "Ok.",
    "Invalid interface ID supplied.",
    "No matching filter for supplied protocol number.",
    "No route matching supplied route ID.",
    "No rule matching supplied rule ID, or rule ID is for default action.",
    "Invalid arguments supplied to add route.",
    "Route or rule supplied already exists.",
    "Route or rule supplied clashes with an existing route or rule.",
    "Too many or too few arguments supplied.",
    "Route number supplied is greater than the number of routes.",
    "Rule number supplied is the default action rule index, or greater than the number of rules.",
    "Internal data structures are already at capacity.",
    "Unknown internal error.",
    "Unsupported action for the protocol selected.",
    "Input supplied does not match the format of the field.",
    "Interface has no DHCP server.",
    "Lease number supplied is negative or outside the lease pool."
]

UnknownErrStr = "Unexpected unknown error."

protocolNums = {
    "icmp": 0x01,
    "tcp": 0x06,
    "udp": 0x11
}

actionNums = {
    1: "Allow",
    2: "Drop",
    3: "Reject",
    4: "Connect"
}

defaultActionRuleIdx = 0

leaseStates = ("Free", "Probing", "Offered", "Bound", "Declined")

############ Helper Functions ############

def htons(portNum):
    if portNum < 0 or portNum > maxPortNum:
        print(f"UI SERVER|ERR: Supplied port number {portNum} is negative or too large.")
        raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])
    return ((portNum & 0xFF) << 8) | ((portNum & 0xFF00) >> 8)

def ipToInt(ipString):
    ipSplit = ipString.split(".")
    if not len(ipSplit) == 4:
        print(f"UI SERVER|ERR: Incorrect format of supplied IP {ipString}.")
        raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])

    ipList = []
    for strDigit in ipSplit:
        try:
            digit = int(strDigit)
            ipList.append(digit)
        except:
            print(f"UI SERVER|ERR: Supplied IP digit {strDigit} is not a valid integer.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])

    for digit in ipList:
        if digit < 0 or digit > maxIpDigit:
            print(f"UI SERVER|ERR: Supplied IP digit {digit} is negative or too large.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])

    ipInt = 0
    for i in range(4):
        ipInt += (ipList[i] << (8 * i))
    return ipInt

def intToIp(ipInt):
    ipString = ""
    prevMaskSum = 0
    for i in range(4):
        mask = pow(2, 8 * (1 + i)) - 1 - prevMaskSum
        if i:
            ipString = ipString + "."
        ipString = ipString + str((ipInt & mask) >> (8 * i))
        prevMaskSum += mask
    return ipString

def tupleToMac(macList):
    macList = list(macList)
    if len(macList) != EthHWAddrLen:
        print(f"UI SERVER|ERR: System supplied MAC address {macList} has too many digits.")
        raise OSError(OSErrInternalError, OSErrStrings[OSErrInternalError])

    # Switch big to little endian
    hexList = list(map(lambda digit: hex(int(digit))[2:], macList))

    # Ensure digits are in the right format
    for i in range(len(hexList)):
        if len(hexList[i]) > 2:
            print(f"UI SERVER|ERR: System supplied MAC address {macList} contains a digit that is too large.")
            raise OSError(OSErrInternalError, OSErrStrings[OSErrInternalError])
        elif len(hexList[i]) < 2:
            hexList[i] = "0" + hexList[i]

    mac = ":".join(hexList)
    return mac

############ Route APIs ############

app = Microdot()

###### Wi-Fi AP control ######

wifiFields = ("band", "channel", "width", "radio_enabled", "ssid")
wifiNoStore = {"Cache-Control": "no-store"}


def wifiUnavailable():
    return {"error": "Wi-Fi control is unavailable."}, 503, wifiNoStore


@app.route("/api/wifi/config", methods=["GET"])
def getWifiConfig(request):
    state = lions_firewall.wifi_snapshot(False)
    if state is None:
        return wifiUnavailable()
    return {"config": state["config"], "capabilities": state["capabilities"], "busy": state["busy"]}, 200, wifiNoStore


@app.route("/api/wifi/config", methods=["POST"])
def setWifiConfig(request):
    try:
        if len(request.body) > 1024 or (request.content_type or "").split(";")[0] != "application/json":
            return {"error": "Expected a JSON configuration."}, 400, wifiNoStore
        update = request.json
        if not isinstance(update, dict) or set(update) - set(wifiFields) - {"passphrase"}:
            return {"error": "Unknown Wi-Fi configuration field."}, 400, wifiNoStore
        state = lions_firewall.wifi_snapshot(False)
        if state is None:
            return wifiUnavailable()
        values = dict(state["config"])
        for key in wifiFields:
            if key in update:
                values[key] = update[key]
        if "passphrase" in update:
            values["passphrase"] = update["passphrase"]
        result = lions_firewall.wifi_config_set(values)
    except Exception:
        return {"error": "Invalid Wi-Fi configuration."}, 400, wifiNoStore
    if result == 0:
        return {"status": "accepted"}, 202, wifiNoStore
    if result == 2:
        return {"error": "A Wi-Fi configuration change is already in progress."}, 409, wifiNoStore
    if result == 3:
        return wifiUnavailable()
    return {"error": "Invalid or unsupported Wi-Fi configuration."}, 400, wifiNoStore


@app.route("/api/wifi/disable", methods=["POST"])
def disableWifi(request):
    if (request.content_type or "").split(";")[0] != "application/json" or len(request.body) > 64:
        return {"error": "Expected a JSON disable request."}, 400, wifiNoStore
    result = lions_firewall.wifi_disable()
    if result != 0:
        return wifiUnavailable()
    return {"status": "accepted"}, 202, wifiNoStore


@app.route("/api/wifi/status", methods=["GET"])
def getWifiStatus(request):
    state = lions_firewall.wifi_snapshot(True)
    if state is None:
        return wifiUnavailable()
    leases = {}
    interface = state["interface"]
    if lions_firewall.dhcp_enabled(interface):
        for index in range(lions_firewall.dhcp_lease_count(interface)):
            lease = lions_firewall.dhcp_lease_get_nth(interface, index)
            if lease is not None and lease[3] == 3:
                leases[tupleToMac(lease[1])] = {"ip": intToIp(lease[0]), "hostname": lease[2]}
    for station in state["stations"]:
        station["mac"] = tupleToMac(station["mac"])
        station.update(leases.get(station["mac"], {"ip": None, "hostname": None}))
    state["status"]["bssid"] = tupleToMac(state["status"]["bssid"])
    return state, 200, wifiNoStore


@app.route("/wifi")
def wifi(request):
    html = """
<!DOCTYPE html>
<html>
<head>
  <meta charset="utf-8">
  <title>Wi-Fi access point</title>
  <link rel="stylesheet" href="/main.css">
</head>
<body>
  <h1>Wi-Fi access point</h1>
  <nav><a href="/">Home</a> | <a href="/interface">Interfaces</a></nav>
  <p>Changing these settings disconnects wireless clients. You can still reach this page over Ethernet.</p>
  <p id="health" role="status">Loading...</p>
  <p id="profile"></p>
  <form id="wifi-form">
    <label>SSID <input id="ssid" required maxlength="32"></label><br>
    <label>New passphrase <input id="passphrase" type="password" minlength="8" maxlength="63"
      autocomplete="new-password" placeholder="Leave blank to keep"></label><br>
    <label>Band <select id="band"></select></label><br>
    <label>Channel width <select id="width"></select></label><br>
    <label>Channel <select id="channel"></select></label><br>
    <label><input id="radio_enabled" type="checkbox"> Radio enabled</label><br>
    <button id="apply" disabled>Apply</button>
    <button id="reload" type="button">Reload settings</button>
    <button id="disable" type="button">Disable Wi-Fi</button>
  </form>

  <h2>Radio status</h2>
  <p id="radio"></p>
  <h2>Connected clients</h2>
  <table>
    <thead><tr><th>MAC</th><th>Host</th><th>IP</th><th>Signal</th><th>RX bytes</th><th>TX bytes</th></tr></thead>
    <tbody id="stations"></tbody>
  </table>
  <h2>Native traffic</h2>
  <p id="link"></p>

  <script>
    const byId = id => document.getElementById(id);
    const widths = ['20 MHz', '40 MHz', '80 MHz'];
    let options = [];
    let waitingForApply = false;
    let loading = false;

    async function api(path, body) {
      const request = body === undefined ? {} : {
        method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)
      };
      const response = await fetch('/api/wifi/' + path, request);
      const data = await response.json();
      if (!response.ok) throw new Error(data.error);
      return data;
    }

    function setChoices(id, values, selected, label) {
      const select = byId(id);
      select.replaceChildren();
      for (const value of [...new Set(values)].sort((a, b) => a - b)) {
        select.add(new Option(label(value), value));
      }
      if (values.includes(selected)) select.value = selected;
    }

    function updateChannels(width = Number(byId('width').value), channel = Number(byId('channel').value)) {
      const band = Number(byId('band').value);
      const available = options.filter(option => option.band === band);
      setChoices('width', available.map(option => option.width), width, value => widths[value]);
      const channels = available.filter(option => option.width === Number(byId('width').value));
      setChoices('channel', channels.map(option => option.channel), channel, String);
    }

    async function loadConfig() {
      const {config, capabilities, busy} = await api('config');
      options = capabilities.options;
      byId('ssid').value = config.ssid;
      byId('passphrase').value = '';
      byId('radio_enabled').checked = config.radio_enabled;
      byId('profile').textContent = config.country + ' · WPA2/WPA3 Personal';
      setChoices('band', options.map(option => option.band), config.band, value => ['2.4 GHz', '5 GHz'][value]);
      updateChannels(config.width, config.channel);
      byId('apply').disabled = busy || waitingForApply || !options.length;
    }

    function showStatus(state) {
      const operations = ['Idle', 'Applying settings', 'Applied', 'Failed', 'Disabled'];
      const results = ['OK', 'invalid message', 'invalid configuration', 'unsupported', 'unavailable',
                       'timeout', 'hostapd failed', 'internal failure'];
      const radio = state.status;
      const radioStates = ['Down', 'Starting', 'Running', 'Failed'];
      byId('health').textContent = operations[state.operation] + ' · ' + results[state.last_result];
      const details = [radioStates[radio.state], radio.station_count + ' clients'];
      if (radio.freq_mhz) details.push(radio.freq_mhz + ' MHz, channel ' + radio.channel + ', ' + widths[radio.width]);
      if (state.stale) details.push('Last known status');
      byId('radio').textContent = details.join(' · ');

      const stations = byId('stations');
      stations.replaceChildren();
      for (const station of state.stations) {
        const signal = station.signal_dbm === null ? null : station.signal_dbm + ' dBm';
        const row = stations.insertRow();
        for (const value of [station.mac, station.hostname, station.ip, signal, station.rx_bytes, station.tx_bytes]) {
          row.insertCell().textContent = value ?? '—';
        }
      }
      const {enabled, rx, tx} = state.link;
      byId('link').textContent = (enabled ? 'Enabled' : 'Disabled') + ' · RX: ' + rx.packets + ' packets, ' +
        rx.bytes + ' bytes · TX: ' + tx.packets + ' packets, ' + tx.bytes + ' bytes';
    }

    async function refresh() {
      if (document.hidden || loading) return;
      loading = true;
      const checkApply = waitingForApply;
      try {
        const state = await api('status');
        if ((checkApply && !state.busy) || (!options.length && state.ready)) {
          await loadConfig();
          if (checkApply) waitingForApply = false;
        }
        byId('apply').disabled = waitingForApply || state.busy || !state.ready || !options.length;
        showStatus(state);
      } catch (error) {
        byId('health').textContent = error.message;
      } finally {
        loading = false;
      }
    }

    async function update(path, settings) {
      try {
        await api(path, settings);
        waitingForApply = true;
        byId('passphrase').value = '';
        byId('apply').disabled = true;
        await refresh();
      } catch (error) {
        byId('health').textContent = error.message;
      }
    }

    byId('wifi-form').onsubmit = event => {
      event.preventDefault();
      const settings = {ssid: byId('ssid').value, radio_enabled: byId('radio_enabled').checked};
      for (const key of ['band', 'channel', 'width']) settings[key] = Number(byId(key).value);
      if (byId('passphrase').value) settings.passphrase = byId('passphrase').value;
      update('config', settings);
    };
    byId('disable').onclick = () => update('disable', {});
    byId('reload').onclick = () => loadConfig().catch(error => byId('health').textContent = error.message);
    byId('band').onchange = byId('width').onchange = () => updateChannels();
    document.addEventListener('visibilitychange', refresh);
    setInterval(refresh, 2000);
    loadConfig().then(refresh).catch(error => byId('health').textContent = error.message);
  </script>
</body>
</html>
"""
    return Response(body=html, headers={"Content-Type": "text/html", "Cache-Control": "no-store"})


###### Interface methods ######

# Get all interface details
@app.route("/api/interfaces", methods=["GET"])
def getInterfaces(request):
    try:
        count = lions_firewall.interface_count_get()
        interfaces = []
        for i in range(count):
            ip, subnet, gateway, dns, lease_remaining, dhcp = lions_firewall.interface_net_state_get(i)
            interfaces.append({
                "interface": lions_firewall.interface_name_get(i),
                "mac": tupleToMac(lions_firewall.interface_mac_get(i)),
                "ip": intToIp(ip) if ip != 0 else None,
                "subnet": subnet,
                "gateway": intToIp(gateway) if gateway != 0 else None,
                "dns": intToIp(dns) if dns != 0 else None,
                "lease_remaining": lease_remaining,
                "dhcp": dhcp,
            })
        return {"interfaces": interfaces}, 200, {"Cache-Control": "no-store"}
    except OSError as OSErr:
        print(f"UI SERVER|ERR: OS Error: getInterfaces: {OSErrStrings[OSErr.errno]}")
        return {"error": OSErrStrings[OSErr.errno]}, 404
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: getInterfaces: {exception}.")
        return {"error": UnknownErrStr}, 404

###### Routing config methods ######

# Get routes
@app.route("/api/routes", methods=["GET"])
def getRoutes(request):
    try:
        if lions_firewall.interface_count_get() == 0:
            print("UI SERVER|ERR: Firewall config not loaded (no interfaces).")
            return {"error": "Firewall config not loaded."}, 503
        routes = []
        route_count = lions_firewall.route_count()
        for i in range(route_count):
            route = lions_firewall.route_get_nth(i)
            routes.append({
                "id": route[0],
                "ip": intToIp(route[1]),
                "subnet": route[2],
                "next_hop": intToIp(route[3]),
                "interface": route[4],
            })
        return {"routes": routes}
    except OSError as OSErr:
        print(f"UI SERVER|ERR: OS Error: getRoutes: {OSErrStrings[OSErr.errno]}")
        return {"error": OSErrStrings[OSErr.errno]}, 404
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: getRoutes: {exception}.")
        return {"error": UnknownErrStr}, 404

# Delete a route
@app.route("/api/routes/<int:routeId>", methods=["DELETE"])
def deleteRoute(request, routeId):
    try:
        lions_firewall.route_delete(routeId)
        return {"status": "ok"}
    except OSError as OSErr:
        print(f"UI SERVER|ERR: OS Error: deleteRoute: {OSErrStrings[OSErr.errno]}")
        return {"error": OSErrStrings[OSErr.errno]}, 404
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: deleteRoute: {exception}.")
        return {"error": UnknownErrStr}, 404


# Add a route
@app.route("/api/routes", methods=["POST"])
def addRoute(request):
    try:
        newRoute = request.json
        interfaceInt = newRoute.get("interface")
        if interfaceInt < 0 or interfaceInt >= lions_firewall.interface_count_get():
            print(f"UI SERVER|ERR: Supplied interface integer {interfaceInt} does not match existing interfaces.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])

        subnet = newRoute.get("subnet")
        if subnet < 0 or subnet > maxSubnetMask:
            print(f"UI SERVER|ERR: Supplied subnet mask {subnet} is invalid.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])

        # No IP needed for subnet == 0: route matches all IP
        if subnet == 0:
            ip = 0
        else:
            ip = ipToInt(newRoute.get("ip"))

        nextHop = newRoute.get("next_hop")
        if len(nextHop) == 0 or nextHop == "0":
          nextHop = 0
        else:
          nextHop = ipToInt(nextHop)

        lions_firewall.route_add(interfaceInt, ip, subnet, nextHop)
        newRouteOut = {"interface": interfaceInt, "ip": ip, "next_hop": nextHop}

        return {"status": "ok", "route": newRouteOut}, 201
    except OSError as OSErr:
        print(f"UI SERVER|ERR: OS Error: addRoute: {OSErrStrings[OSErr.errno]}")
        return {"error": OSErrStrings[OSErr.errno]}, 404
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: addRoute: {exception}.")
        return {"error": UnknownErrStr}, 404


###### Filter rule methods ######

# Get rules and default rules for an interface filter
@app.route("/api/rules/<string:protocolStr>/<int:interfaceInt>", methods=["GET"])
def getRules(request, protocolStr, interfaceInt):
    try:
        if interfaceInt < 0 or interfaceInt >= lions_firewall.interface_count_get():
            print(f"UI SERVER|ERR: Supplied interface integer {interfaceInt} does not match existing interfaces.")
            raise OSError(OSErrInvalidInterface, OSErrStrings[OSErrInvalidInterface])

        if protocolStr not in protocolNums.keys():
            print(f"UI SERVER|ERR: Supplied protocol string {protocolStr} does not match existing filters.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])
        protocol = protocolNums[protocolStr]

        defaultAction = lions_firewall.filter_get_default_action(interfaceInt, protocol)
        rules = []
        # ignore default rule at position 0
        for i in range(defaultActionRuleIdx + 1, lions_firewall.rule_count(interfaceInt, protocol)):
            rule = lions_firewall.rule_get_nth(interfaceInt, protocol, i)
            rules.append({
                "id": rule[0],
                "src_ip": intToIp(rule[1]),
                "src_port": htons(rule[2]),
                "src_port_any": rule[3],
                "dest_ip": intToIp(rule[4]),
                "dest_port": htons(rule[5]),
                "dest_port_any": rule[6],
                "src_subnet": rule[7],
                "dest_subnet": rule[8],
                "action": actionNums[rule[9]]
            })
        return {"default_action": defaultAction, "rules": rules}
    except OSError as OSErr:
        print(f"UI SERVER|ERR: OS Error: getRules: {OSErrStrings[OSErr.errno]}")
        return {"error": OSErrStrings[OSErr.errno]}, 404
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: getRules: {exception}.")
        return {"error": UnknownErrStr}, 404


# Delete a rule for an interface filter
@app.route("/api/rules/<string:protocolStr>/<int:ruleId>/<int:interfaceInt>", methods=["DELETE"])
def deleteRule(request, protocolStr, ruleId, interfaceInt):
    try:
        if interfaceInt < 0 or interfaceInt >= lions_firewall.interface_count_get():
            print(f"UI SERVER|ERR: Supplied interface integer {interfaceInt} does not match existing interfaces.")
            raise OSError(OSErrInvalidInterface, OSErrStrings[OSErrInvalidInterface])

        if protocolStr not in protocolNums.keys():
            print(f"UI SERVER|ERR: Supplied protocol string {protocolStr} does not match existing filters.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])
        protocol = protocolNums[protocolStr]

        lions_firewall.rule_delete(interfaceInt, ruleId, protocol)
        return {"status": "ok"}
    except OSError as OSErr:
        print(f"UI SERVER|ERR: OS Error: deleteRule: {OSErrStrings[OSErr.errno]}")
        return {"error": OSErrStrings[OSErr.errno]}, 404
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: deleteRule: {exception}.")
        return {"error": UnknownErrStr}, 404


# Add a new default action for an interface filter
@app.route("/api/rules/<string:protocolStr>/default/<int:action>/<int:interfaceInt>", methods=["POST"])
def setDefaultAction(request, protocolStr, action, interfaceInt):
    try:
        if interfaceInt < 0 or interfaceInt >= lions_firewall.interface_count_get():
            print(f"UI SERVER|ERR: Supplied interface integer {interfaceInt} does not match existing interfaces.")
            raise OSError(OSErrInvalidInterface, OSErrStrings[OSErrInvalidInterface])

        if protocolStr not in protocolNums.keys():
            print(f"UI SERVER|ERR: Supplied protocol string {protocolStr} does not match existing filters.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])
        protocol = protocolNums[protocolStr]

        lions_firewall.filter_set_default_action(interfaceInt, protocol, action)
        return {"status": "ok"}, 201
    except OSError as OSErr:
        print(f"UI SERVER|ERR: OS Error: setDefaultAction: {OSErrStrings[OSErr.errno]}")
        return {"error": OSErrStrings[OSErr.errno]}, 404
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: setDefaultAction: {exception}.")
        return {"error": UnknownErrStr}, 404


# Add a new rule for an interface filter
@app.route("/api/rules/<string:protocolStr>", methods=["POST"])
def addRule(request, protocolStr):
    try:
        if protocolStr not in protocolNums.keys():
            print(f"UI SERVER|ERR: Supplied protocol string {protocolStr} does not match existing filters.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])
        protocol = protocolNums[protocolStr]

        newRule = request.json
        interfaceInt = newRule.get("interface")
        if interfaceInt < 0 or interfaceInt >= lions_firewall.interface_count_get():
            print(f"UI SERVER|ERR: Supplied interface integer {interfaceInt} does not match existing interfaces.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])

        srcSubnet = newRule.get("src_subnet")
        if srcSubnet < 0 or srcSubnet > maxSubnetMask:
            print(f"UI SERVER|ERR: Supplied source subnet mask {srcSubnet} is invalid.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])

        # No IP needed for subnet == 0: rule matches all IP
        if srcSubnet == 0:
            srcIp = 0
        else:
            srcIp = ipToInt(newRule.get("src_ip"))

        destSubnet = newRule.get("dest_subnet")
        if destSubnet < 0 or destSubnet > maxSubnetMask:
            print(f"UI SERVER|ERR: Supplied destination subnet mask {destSubnet} is invalid.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])

        # No IP needed for subnet == 0: rule matches all IP
        if destSubnet == 0:
            destIp = 0
        else:
            destIp = ipToInt(newRule.get("dest_ip"))

        action = newRule.get("action")
        if action not in actionNums.keys():
            print(f"UI SERVER|ERR: Supplied invalid action {action}.")
            raise OSError(OSErrInvalidInput, OSErrStrings[OSErrInvalidInput])

        srcPort = newRule.get("src_port")
        if not srcPort or protocol == protocolNums["icmp"]:
            srcPort = 0
            srcPortAny = True
        else:
            srcPort = htons(int(srcPort))
            srcPortAny = False

        destPort = newRule.get("dest_port")
        if not destPort or protocol == protocolNums["icmp"]:
            destPort = 0
            destPortAny = True
        else:
            destPort = htons(int(destPort))
            destPortAny = False

        ruleId = lions_firewall.rule_add(interfaceInt, protocol, srcIp, srcPort, srcPortAny,
                                         srcSubnet, destIp, destPort, destPortAny, destSubnet, action)
        return {"status": "ok", "rule": {"id": ruleId}}, 201
    except OSError as OSErr:
        print(f"UI SERVER|ERR: OS Error: addRule: {OSErrStrings[OSErr.errno]}")
        return {"error": OSErrStrings[OSErr.errno]}, 404
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: addRule: {exception}.")
        return {"error": UnknownErrStr}, 404

###### Ping Response methods ######
# Set ping response for an interface
@app.route("/api/ping/<int:interfaceInt>/<int:enabled>", methods=["POST"])
def setPingResponse(request, interfaceInt, enabled):
    try:
        if interfaceInt < 0 or interfaceInt >= lions_firewall.interface_count_get():
            print(f"UI SERVER|ERR: Supplied interface integer {interfaceInt} does not match existing interfaces.")
            raise OSError(OSErrInvalidInterface, OSErrStrings[OSErrInvalidInterface])

        lions_firewall.ping_response_set(interfaceInt, bool(enabled))
        return {"status": "ok", "ping_enabled": bool(enabled)}
    except OSError as OSErr:
        print(f"UI SERVER|ERR: OS Error: setPingResponse: {OSErrStrings[OSErr.errno]}")
        return {"error": OSErrStrings[OSErr.errno]}, 404
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: setPingResponse: {exception}.")
        return {"error": UnknownErrStr}, 404

@app.route("/api/ping/<int:interfaceInt>", methods=["GET"])
def getPing(request, interfaceInt):
    try:
        if interfaceInt < 0 or interfaceInt >= lions_firewall.interface_count_get():
            print(f"UI SERVER|ERR: Supplied interface integer {interfaceInt} does not match existing interfaces.")
            raise OSError(OSErrInvalidInterface, OSErrStrings[OSErrInvalidInterface])

        enabled = lions_firewall.ping_response_get(interfaceInt)
        return {"ping_enabled": bool(enabled)}
    except OSError as OSErr:
        print(f"UI SERVER|ERR: OS Error: getRules: {OSErrStrings[OSErr.errno]}")
        return {"error": OSErrStrings[OSErr.errno]}, 404
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: getRules: {exception}.")
        return {"error": UnknownErrStr}, 404


###### DHCP lease methods ######

# Get DHCP lease status for each interface with a DHCP server
@app.route("/api/leases", methods=["GET"])
def getLeases(request):
    try:
        interfaces = []
        for i in range(lions_firewall.interface_count_get()):
            if not lions_firewall.dhcp_enabled(i):
                continue
            leases = []
            for n in range(lions_firewall.dhcp_lease_count(i)):
                lease = lions_firewall.dhcp_lease_get_nth(i, n)
                if lease is None:
                    continue
                state = lease[3]
                leases.append({
                    "ip": intToIp(lease[0]),
                    "mac": tupleToMac(lease[1]),
                    "hostname": lease[2],
                    "state": leaseStates[state] if 0 <= state < len(leaseStates) else "Unknown",
                    "expires_in": lease[4],
                })
            interfaces.append({
                "interface": lions_firewall.interface_name_get(i),
                "leases": leases,
            })
        return {"interfaces": interfaces}, 200, {"Cache-Control": "no-store"}
    except OSError as OSErr:
        message = OSErrStrings[OSErr.errno] if 0 <= OSErr.errno < len(OSErrStrings) else UnknownErrStr
        print(f"UI SERVER|ERR: OS Error: getLeases: {message}")
        return {"error": message}, 500
    except Exception as exception:
        print(f"UI SERVER|ERR: Unknown Error: getLeases: {exception}.")
        return {"error": UnknownErrStr}, 500


############ Web UI routes ############

@app.route("/")
def index(request):
    html = """
<!DOCTYPE html>
<html>
  <head>
    <meta charset="utf-8">
    <title>Firewall Config</title>
    <link rel="stylesheet" href="/main.css">
  </head>
  <body>
    <h1>Firewall Configuration</h1>
    <nav>
      <a href="/">Home</a> | <a href="/routing_config">Routing Config</a> | <a href="/rules">Rules</a> | <a href="/interface">Interface</a> | <a href="/ping_settings">Ping Settings</a> | <a href="/dhcp_leases">DHCP Leases</a> | <a href="/wifi">Wi-Fi</a>
    </nav>
  </body>
</html>
"""
    return Response(body=html, headers={"Content-Type": "text/html"})

@app.route("/interface")
def index(request):
    html = """
<!DOCTYPE html>
<html>
  <head>
    <meta charset="utf-8">
    <title>Firewall Config</title>
    <link rel="stylesheet" href="/main.css">
  </head>
  <body>
    <h1>Firewall Configuration</h1>
    <nav>
      <a href="/">Home</a> | <a href="/routing_config">Routing Config</a> | <a href="/rules">Rules</a> | <a href="/interface">Interface</a> | <a href="/ping_settings">Ping Settings</a> | <a href="/dhcp_leases">DHCP Leases</a> | <a href="/wifi">Wi-Fi</a>
    </nav>
    <div id="interfaces-container">
      <table border="1">
        <thead>
          <tr>
            <th>Interface</th>
            <th>MAC Address</th>
            <th>Network IP</th>
            <th>Source</th>
            <th>Gateway</th>
            <th>Learned DNS</th>
            <th>Lease Remaining</th>
          </tr>
        </thead>
        <tbody id="interfaces-body">
          <tr><td colspan="7">Loading interface data...</td></tr>
        </tbody>
      </table>
    </div>
    <script>
      document.addEventListener("DOMContentLoaded", function() {
        var tbody = document.getElementById("interfaces-body");
        var loading = false;

        function showMessage(text) {
          tbody.textContent = "";
          var row = document.createElement("tr");
          var cell = document.createElement("td");
          cell.colSpan = 7;
          cell.textContent = text;
          row.appendChild(cell);
          tbody.appendChild(row);
        }

        function leaseTime(info) {
          if (!info.dhcp || !info.ip) {
            return "-";
          }
          if (info.lease_remaining === null) {
            return "Infinite";
          }
          var seconds = info.lease_remaining;
          var hours = Math.floor(seconds / 3600);
          var minutes = Math.floor(seconds / 60) % 60;
          return (hours ? hours + "h " : "") +
                 (hours || minutes ? minutes + "m " : "") + (seconds % 60) + "s";
        }

        function loadInterfaces() {
          if (loading) {
            return;
          }
          loading = true;
          fetch("/api/interfaces", { cache: "no-store" })
          .then(function(response) { return response.json(); })
          .then(function(data) {
            if (data.error) {
              showMessage("Error: " + data.error);
              return;
            }
            if (data.interfaces.length === 0) {
              showMessage("No interfaces found");
              return;
            }
            tbody.textContent = "";
            data.interfaces.forEach(function(info) {
              var row = document.createElement("tr");
              var cells = [info.interface, info.mac,
                           info.ip ? info.ip + "/" + info.subnet : "Awaiting DHCP lease",
                           info.dhcp ? "DHCP" : "Static", info.gateway || "-",
                           info.dns || "-", leaseTime(info)];
              cells.forEach(function(text) {
                var cell = document.createElement("td");
                cell.textContent = text;
                row.appendChild(cell);
              });
              tbody.appendChild(row);
            });
          })
          .catch(function(err) {
            showMessage("Error retrieving interfaces");
          })
          .finally(function() {
            loading = false;
          });
        }

        loadInterfaces();
        setInterval(loadInterfaces, 5000);
      });
    </script>
  </body>
</html>
"""
    return Response(body=html, headers={"Content-Type": "text/html"})

@app.route("/routing_config")
def config(request):
    html = """
<!DOCTYPE html>
<html>
  <head>
    <meta charset="utf-8">
    <title>Routing Config Page</title>
    <link rel="stylesheet" href="/main.css">
  </head>
  <body>
    <h1>Routing Configuration Page</h1>
    <nav>
      <a href="/">Home</a> | <a href="/routing_config">Routing Config</a> | <a href="/rules">Rules</a> | <a href="/interface">Interface</a> | <a href="/ping_settings">Ping Settings</a> | <a href="/dhcp_leases">DHCP Leases</a> | <a href="/wifi">Wi-Fi</a>
    </nav>

    <h2>Routing Table</h2>
    <table border="1">
      <thead>
        <tr>
          <th>ID</th>
          <th>IP</th>
          <th>Subnet</th>
          <th>Next Hop</th>
          <th>Interface</th>
          <th></th>
        </tr>
      </thead>
      <tbody id="routes-body">
        <tr>
          <td colspan="6">Loading routes...</td>
        </tr>
      </tbody>
    </table>


    <h3>Add New Route</h3>
    <p>
      Interface: <select id="new-interface"></select><br>
      IP: <input type="text" id="new-ip" placeholder="e.g. 10.0.0.0"><br>
      Subnet: <input type="number" id="new-subnet" placeholder="e.g. 24"><br>
      Next hop: <input type="text" id="new-next-hop" placeholder="e.g. 10.0.0.0"><br>
      <button id="add-route-btn">Add Route</button>
    </p>

    <script>
      document.addEventListener("DOMContentLoaded", function() {
        var interfaceMap = {};

        function loadInterfaces() {
          return fetch("/api/interfaces")
            .then(function(response) { return response.json(); })
            .then(function(data) {
              if (data.error) { return; }
              var select = document.getElementById("new-interface");
              select.innerHTML = "";
              data.interfaces.forEach(function(info, i) {
                interfaceMap[i] = info.interface;
                var opt = document.createElement("option");
                opt.value = i;
                opt.textContent = info.interface;
                select.appendChild(opt);
              });
            });
        }

        function loadRoutes() {
          var routesBody = document.getElementById("routes-body");
          routesBody.innerHTML = "";
          fetch("/api/routes")
            .then(function(response) { return response.json(); })
            .then(function(data) {
              if (data.routes.length === 0) {
                let row = document.createElement("tr");
                row.innerHTML = "<td colspan='6'>No routes available</td>";
                routesBody.appendChild(row);
              } else {
                data.routes.forEach(function(route) {
                  let row = document.createElement("tr");

                  let cellId = document.createElement("td");
                  cellId.textContent = route.id;
                  row.appendChild(cellId);

                  let cellDest = document.createElement("td");
                  cellDest.textContent = route.subnet ? route.ip : "-";
                  row.appendChild(cellDest);

                  let cellSubnet = document.createElement("td");
                  cellSubnet.textContent = route.subnet ? route.subnet : "-";
                  row.appendChild(cellSubnet);

                  let cellNextHop = document.createElement("td");
                  cellNextHop.textContent = route.next_hop;
                  row.appendChild(cellNextHop);

                  let cellInterface = document.createElement("td");
                  cellInterface.textContent = interfaceMap[route.interface] ?? route.interface;
                  row.appendChild(cellInterface);

                  let cellActions = document.createElement("td");
                  let delBtn = document.createElement("button");
                  delBtn.textContent = "Delete";
                  delBtn.addEventListener("click", function() {
                    fetch("/api/routes/" + route.id, { method: "DELETE" })
                      .then(function(r) { return r.json(); })
                      .then(function(d) {
                        if (d.error) {
                          alert(d.error);
                        } else {
                          alert("Route deleted successfully!");
                        }
                        loadRoutes();
                      })
                      .catch(function() { alert("Error deleting route"); });
                  });
                  cellActions.appendChild(delBtn);
                  row.appendChild(cellActions);

                  routesBody.appendChild(row);
                });
              }
            })
            .catch(function(err) {
              let row = document.createElement("tr");
              row.innerHTML = "<td colspan='6'>Error retrieving routes</td>";
              routesBody.appendChild(row);
            });
        }

        loadInterfaces().then(loadRoutes);

        document.getElementById("add-route-btn").addEventListener("click", function() {
          var interfaceId = Number(document.getElementById("new-interface").value);
          var ip = document.getElementById("new-ip").value;
          var subnet = Number(document.getElementById("new-subnet").value);
          var next_hop = document.getElementById("new-next-hop").value;
          fetch("/api/routes", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ interface: interfaceId, ip: ip, subnet: subnet, next_hop: next_hop})
          })
          .then(function(r) { return r.json(); })
          .then(function(d) {
            if (d.error) {
              alert(d.error);
            } else {
              alert("Route added successfully!");
              loadRoutes();
            }
          })
          .catch(function() { alert("Error adding route"); });
        });
      });
    </script>
  </body>
</html>
"""
    return Response(body=html, headers={"Content-Type": "text/html"})

@app.route("/rules/<string:protocol>")
def rules(request, protocol):
    html = """
<!DOCTYPE html>
<html>
  <head>
    <meta charset="utf-8">
    <title>Firewall Rules</title>
    <link rel="stylesheet" href="/main.css">
  </head>
  <body>
    <h1>Firewall Rules</h1>
    <nav>
      <a href="/">Home</a> | <a href="/routing_config">Routing Config</a> | <a href="/rules">Rules</a> | <a href="/interface">Interface</a> | <a href="/ping_settings">Ping Settings</a> | <a href="/dhcp_leases">DHCP Leases</a> | <a href="/wifi">Wi-Fi</a>
    </nav>
    <div style="display: flex; flex-direction: column; margin-top: 1rem">
      <a href="/rules/udp">UDP</a>
      <a href="/rules/tcp">TCP</a>
      <a href="/rules/icmp">ICMP</a>
    </div>
    <h1>INSERT_PROTOCOL_UPPER rules</h1>
    <div style="margin-bottom: 1rem;">
      Interface:
      <select id="rules-interface"></select>
    </div>
    <div class="default-action-container">
      <h4>Default action</h4>
      <div>
        <select name="default-action" id="default-action">
          <option value="1">Allow</option>
          <option value="2">Drop</option>
          <option value="3">Reject</option>
          <option value="4">Connect</option>
        </select>
        <button id="set-default-action-btn">Update Default</button>
      </div>
    </div>
    <table border="1">
      <thead>
        <tr>
          <th>ID</th>
          <th>Source IP</th>
          <th>Source Port</th>
          <th>Destination IP</th>
          <th>Destination Port</th>
          <th>Source Subnet</th>
          <th>Destination Subnet</th>
          <th>Action</th>
          <th></th>
        </tr>
      </thead>
      <tbody id="rules-body">
        <tr><td colspan="9">Loading rules...</td></tr>
      </tbody>
    </table>

    <h2>Add New Rule</h2>
      Source IP: <input type="text" id="new-src-ip" placeholder="e.g. 192.168.10.3"><br>
      Source Port: <input type="number" id="new-src-port" placeholder="e.g. 24"><br>
      Source Subnet: <input type="number" id="new-src-subnet" placeholder="e.g. 16"><br>
      Destination IP: <input type="text" id="new-dest-ip" placeholder="e.g. 192.168.10.3"><br>
      Destination Port: <input type="number" id="new-dest-port" placeholder="e.g. 24"><br>
      Destination Subnet: <input type="number" id="new-dest-subnet" placeholder="e.g. 16"><br>
      Action
      <select name="action" id="new-action">
        <option value="">Rule Action</option>
        <option value="1">Allow</option>
        <option value="2">Drop</option>
        <option value="3">Reject</option>
        <option value="4">Connect</option>
      </select>
      <button id="add-rule-btn">Add Rule</button>
    </p>

    <script>
      document.addEventListener("DOMContentLoaded", function() {
        function loadInterfaces() {
          return fetch("/api/interfaces")
            .then(function(response) { return response.json(); })
            .then(function(data) {
              if (data.error) { return; }
              var select = document.getElementById("rules-interface");
              select.innerHTML = "";
              data.interfaces.forEach(function(info, i) {
                var option = document.createElement("option");
                option.value = i;
                option.textContent = info.interface;
                select.appendChild(option);
              });
            });
        }

        function loadRules() {
          var rulesBody = document.getElementById("rules-body");
          rulesBody.innerHTML = "";
          var defaultAction = document.getElementById("default-action");
          var interfaceId = Number(document.getElementById("rules-interface").value);
          fetch("/api/rules/INSERT_PROTOCOL/" + interfaceId)
            .then(function(response) { return response.json(); })
            .then(function(data) {
              for (let i = 0; i < defaultAction.options.length; i++) {
                if (data.default_action == defaultAction.options[i].value) {
                  defaultAction.options[i].selected = true;
                } else {
                  defaultAction.options[i].selected = false;
                }
              }
              if (data.rules.length === 0) {
                var row = document.createElement("tr");
                row.innerHTML = "<td colspan='9'>No rules available</td>";
                rulesBody.appendChild(row);
              } else {
                data.rules.forEach(function(rule) {
                  var row = document.createElement("tr");
                  let id = row.insertCell();
                  id.textContent = rule.id;
                  let srcIp = row.insertCell();
                  srcIp.textContent = rule.src_subnet ? rule.src_ip : "-";
                  let srcPort = row.insertCell();
                  srcPort.textContent = rule.src_port_any ? "-" : rule.src_port;
                  let destIp = row.insertCell();
                  destIp.textContent = rule.dest_subnet ? rule.dest_ip : "-";
                  let destPort = row.insertCell();
                  destPort.textContent = rule.dest_port_any ? "-" : rule.dest_port;
                  let srcSubnet = row.insertCell();
                  srcSubnet.textContent = rule.src_subnet ? rule.src_subnet : "-";
                  let destSubnet = row.insertCell();
                  destSubnet.textContent = rule.dest_subnet ? rule.dest_subnet : "-";
                  let action = row.insertCell();
                  action.textContent = rule.action;
                  let buttonCell = row.insertCell();
                  let button = document.createElement("button");
                  button.textContent = "Delete";
                  button.addEventListener("click", function() {
                    deleteRule(rule.id);
                  });
                  buttonCell.appendChild(button);
                  rulesBody.appendChild(row);
                });
              }
            })
            .catch(function(err) {
              var row = document.createElement("tr");
              row.innerHTML = "<td colspan='9'>Error retrieving rules</td>";
              rulesBody.appendChild(row);
            });
        }

        window.deleteRule = function(ruleId) {
          var interfaceId = Number(document.getElementById("rules-interface").value);
          fetch("/api/rules/INSERT_PROTOCOL/" + ruleId + "/" + interfaceId, {
            method: "DELETE",
            headers: { "Content-Type": "application/json" }
          })
          .then(function(r) { return r.json(); })
          .then(function(d) {
            if (d.error) {
              alert(d.error);
            } else {
              alert("Rule deleted successfully!");
            }
            loadRules();
          })
          .catch(function() { alert("Error deleting rule"); });
        }

        document.getElementById("set-default-action-btn").addEventListener("click", function() {
          var interfaceId = Number(document.getElementById("rules-interface").value);
          var newDefaultAction = document.getElementById("default-action").value;
          fetch("/api/rules/INSERT_PROTOCOL/default/" + newDefaultAction + "/" + interfaceId, {
            method: "POST",
          })
          .then(function(r) { return r.json(); })
          .then(function(d) {
            if (d.error) {
              alert(d.error);
            } else {
              alert("Default action updated successfully!");
            }
            loadRules();
          })
          .catch(function() { alert("Error updating default action"); });
        });

        document.getElementById("add-rule-btn").addEventListener("click", function() {
          var interfaceId = Number(document.getElementById("rules-interface").value);
          var srcIp = document.getElementById("new-src-ip").value;
          var srcPort = document.getElementById("new-src-port").value;
          var srcSubnet = Number(document.getElementById("new-src-subnet").value);
          var destIp = document.getElementById("new-dest-ip").value;
          var destPort = document.getElementById("new-dest-port").value;
          var destSubnet = Number(document.getElementById("new-dest-subnet").value);
          var action = Number(document.getElementById("new-action").value);
          var body = JSON.stringify({
            interface: interfaceId,
            src_ip: srcIp,
            src_port: srcPort,
            src_subnet: srcSubnet,
            dest_ip: destIp,
            dest_port: destPort,
            dest_subnet: destSubnet,
            action: action,
          });
          fetch("/api/rules/INSERT_PROTOCOL", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: body,
          })
          .then(function(r) { return r.json(); })
          .then(function(d) {
            if (d.error) {
              alert(d.error);
            } else {
              alert("Rule added successfully!");
              loadRules();
            }
          })
          .catch(function() { alert("Error adding rule"); });
        });

        document.getElementById("rules-interface").addEventListener("change", function() {
          loadRules();
        });

        loadInterfaces().then(function() {
          loadRules();
        });
      });
    </script>
  </body>
</html>
"""
    html = html.replace("INSERT_PROTOCOL_UPPER", protocol.upper())
    html = html.replace("INSERT_PROTOCOL", protocol)
    return Response(body=html, headers={"Content-Type": "text/html"})

@app.route("/rules")
def rules(request):
    html = """
<!DOCTYPE html>
<html>
  <head>
    <meta charset="utf-8">
    <title>Firewall Rules</title>
    <link rel="stylesheet" href="/main.css">
  </head>
  <body>
    <h1>Firewall Rules</h1>
    <nav>
      <a href="/">Home</a> | <a href="/routing_config">Routing Config</a> | <a href="/rules">Rules</a> | <a href="/interface">Interface</a> | <a href="/ping_settings">Ping Settings</a> | <a href="/dhcp_leases">DHCP Leases</a> | <a href="/wifi">Wi-Fi</a>
    </nav>
    <div style="display: inline-block; margin-top: 1rem">
      <a href="/rules/udp">UDP</a>
      <a href="/rules/tcp">TCP</a>
      <a href="/rules/icmp">ICMP</a>
    </div>
  </body>
</html>
"""
    return Response(body=html, headers={"Content-Type": "text/html"})

@app.route("/main.css")
def css(request):
    css = """
body {
  font-family: Arial;
}

.monospace {
  font-family: monospace;
}

.default-action-container {
  display: flex;
  flex-direction: column;
  margin-bottom: 1rem;
}
"""
    return Response(body=css, headers={'Content-Type': 'text/css'})
@app.route('/ping_settings')
def ping_settings(request):
    html = """
<!DOCTYPE html>
<html>
  <head>
    <meta charset="utf-8">
    <title>Ping Settings</title>
    <link rel="stylesheet" href="/main.css">
  </head>
  <body>
    <h1>Ping Response Settings</h1>
    <nav>
      <a href="/">Home</a> | <a href="/routing_config">Routing Config</a> | <a href="/rules">Rules</a> | <a href="/interface">Interface</a> | <a href="/ping_settings">Ping Settings</a> | <a href="/dhcp_leases">DHCP Leases</a> | <a href="/wifi">Wi-Fi</a>
  </nav>

    <h2>Toggle Ping Response</h2>
    <p>Control whether the firewall responds to ICMP echo requests (ping) on the selected interface. Default enabled for all interfaces.</p>

    <div class="default-action-container" style="max-width: 18rem;">
      <label for="ping-interface">Interface</label>
      <select id="ping-interface"></select>
    </div>

    <div class="default-action-container">
      <h3 id="ping-interface-title">Ping Status</h3>
      <div>
        <button id="enable-ping-btn">Enable Ping</button>
        <button id="disable-ping-btn">Disable Ping</button>
        <span id="ping-status">Loading...</span>
      </div>
    </div>

    <script>
      function selectedInterfaceName() {
        var select = document.getElementById('ping-interface');
        return select.options[select.selectedIndex].text;
      }

      function updateStatus(statusData) {
        var statusSpan = document.getElementById('ping-status');
        if (statusData.error) {
          statusSpan.textContent = 'Error: ' + statusData.error;
          statusSpan.style.color = 'red';
        } else {
          statusSpan.textContent = statusData.ping_enabled ? 'Enabled' : 'Disabled';
          statusSpan.style.color = statusData.ping_enabled ? 'green' : 'gray';
        }
      }

      function loadPingStatus() {
        var interfaceName = selectedInterfaceName();
        var interfaceNum = Number(document.getElementById('ping-interface').value)
        document.getElementById('ping-interface-title').textContent = interfaceName + ' Ping Status';
        fetch('/api/ping/' + interfaceNum)
          .then(function(response) { return response.json(); })
          .then(function(data) { updateStatus(data); })
          .catch(function() {
            updateStatus({ error: 'Could not load status' });
          });
      }

      function togglePing(enabled) {
        var interfaceNum = Number(document.getElementById('ping-interface').value)
        fetch('/api/ping/' + interfaceNum + '/' + (enabled ? 1 : 0), {
          method: 'POST'
        })
        .then(function(response) { return response.json(); })
        .then(function(data) {
          updateStatus(data);
        })
        .catch(function() {
          alert('Error toggling ping response');
        });
      }

      document.addEventListener("DOMContentLoaded", function() {
        var interfaceSelect = document.getElementById('ping-interface');
        document.getElementById('enable-ping-btn').addEventListener('click', function() {
          togglePing(true);
        });
        document.getElementById('disable-ping-btn').addEventListener('click', function() {
          togglePing(false);
        });
        interfaceSelect.addEventListener('change', loadPingStatus);

        fetch('/api/interfaces')
          .then(function(response) { return response.json(); })
          .then(function(data) {
            if (data.error) {
              updateStatus({ error: data.error });
              return;
            }
            interfaceSelect.innerHTML = '';
            data.interfaces.forEach(function(info, index) {
              var option = document.createElement('option');
              option.value = index;
              option.textContent = info.interface;
              interfaceSelect.appendChild(option);
            });
            loadPingStatus();
          })
          .catch(function() {
            updateStatus({ error: 'Error loading interfaces' });
          });
      });
    </script>
  </body>
</html>
"""
    return Response(body=html, headers={'Content-Type': 'text/html'})

@app.route("/dhcp_leases")
def dhcp_leases(request):
    html = """
<!DOCTYPE html>
<html lang="en">
  <head>
    <meta charset="utf-8">
    <meta name="viewport" content="width=device-width, initial-scale=1">
    <title>DHCP Leases</title>
    <link rel="stylesheet" href="/main.css">
  </head>
  <body>
    <h1>DHCP Leases</h1>
    <nav>
      <a href="/">Home</a> | <a href="/routing_config">Routing Config</a> | <a href="/rules">Rules</a> | <a href="/interface">Interface</a> | <a href="/ping_settings">Ping Settings</a> | <a href="/dhcp_leases" aria-current="page">DHCP Leases</a>
    </nav>
    <p>Addresses reserved or assigned by each interface's DHCP server.</p>
    <button id="refresh-leases" type="button">Refresh</button>
    <p id="leases-status" role="status">Loading lease data...</p>
    <div id="leases-container"></div>
    <script>
      var loadingLeases = false;

      function formatExpiry(seconds) {
        if (seconds <= 0) {
          return "Expired";
        }
        var hours = Math.floor(seconds / 3600);
        var minutes = Math.floor((seconds % 3600) / 60);
        if (hours > 0) {
          return hours + "h " + minutes + "m";
        }
        if (minutes > 0) {
          return minutes + "m " + (seconds % 60) + "s";
        }
        return seconds + "s";
      }

      function appendCell(row, tag, text) {
        var cell = document.createElement(tag);
        cell.textContent = text;
        if (tag === "th") {
          cell.scope = "col";
        }
        row.appendChild(cell);
      }

      function loadLeases() {
        if (loadingLeases) {
          return;
        }
        loadingLeases = true;
        var refresh = document.getElementById("refresh-leases");
        var status = document.getElementById("leases-status");
        var container = document.getElementById("leases-container");
        refresh.disabled = true;
        fetch("/api/leases", { cache: "no-store" })
          .then(function(response) {
            if (!response.ok) {
              throw new Error("Error retrieving leases. Select Refresh to try again.");
            }
            return response.json();
          })
          .then(function(data) {
            if (data.error) {
              throw new Error(data.error);
            }
            container.textContent = "";
            if (data.interfaces.length === 0) {
              status.textContent = "DHCP is not enabled on any interface.";
              return;
            }
            data.interfaces.forEach(function(info) {
              var heading = document.createElement("h2");
              heading.textContent = info.interface;
              container.appendChild(heading);
              var wrapper = document.createElement("div");
              wrapper.style.overflowX = "auto";
              var table = document.createElement("table");
              table.setAttribute("border", "1");
              var thead = document.createElement("thead");
              var header = document.createElement("tr");
              ["IP", "MAC Address", "Hostname", "State", "Time Remaining"].forEach(function(label) {
                appendCell(header, "th", label);
              });
              thead.appendChild(header);
              table.appendChild(thead);
              var tbody = document.createElement("tbody");
              if (info.leases.length === 0) {
                var emptyRow = document.createElement("tr");
                var emptyCell = document.createElement("td");
                emptyCell.colSpan = 5;
                emptyCell.textContent = "No leases";
                emptyRow.appendChild(emptyCell);
                tbody.appendChild(emptyRow);
              }
              info.leases.forEach(function(lease) {
                var row = document.createElement("tr");
                appendCell(row, "td", lease.ip);
                appendCell(row, "td", lease.mac);
                appendCell(row, "td", lease.hostname || "-");
                appendCell(row, "td", lease.state);
                appendCell(row, "td", formatExpiry(lease.expires_in));
                tbody.appendChild(row);
              });
              table.appendChild(tbody);
              wrapper.appendChild(table);
              container.appendChild(wrapper);
            });
            status.textContent = "Updates every 5 seconds.";
          })
          .catch(function(error) {
            container.textContent = "";
            status.textContent = error.message || "Error retrieving leases. Select Refresh to try again.";
          })
          .then(function() {
            loadingLeases = false;
            refresh.disabled = false;
          });
      }

      document.addEventListener("DOMContentLoaded", function() {
        document.getElementById("refresh-leases").addEventListener("click", loadLeases);
        loadLeases();
        setInterval(loadLeases, 5000);
      });
    </script>
  </body>
</html>
"""
    return Response(body=html, headers={"Content-Type": "text/html"})

app.run(debug=True, port=80)
