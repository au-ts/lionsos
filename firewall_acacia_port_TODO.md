# Notes on Firewall Acacia port

## Acacia Branch
* Currently must use WIP microkit_acacia branch [firewall_acacia_port](https://github.com/au-ts/microkit_acacia/tree/courtney/firewall_acacia_port)

## Porting TODOs
* Clean up and merge Acacia branch firewall_acacia_port
* Clean up and merge sDDF branch firewall_acacia_port
* Ensure uninitialised config structs are asserted to be initialised when generating config structs

## Incidental TODOs
* Rename routing.c to router.c
* Handle the router packet waiting queues being full
* Router should not forward traffic destined for it's own IP address on different interfaces

## Per file TODOS
* component_interface.py:
    * Documentation
    * Change add_client to connect_client
* data_structures.py:
    * Documentation
* interface_config.py:
    * Documentation
* util.py:
    * Documentation

## Notes on lionsos.org documentation:
* Document how config structs are used (initialised at init of each class)
* Document which class is responsible for having the `connect_*` method (if it's sharing its own fields, then it has the method, otherwise who is providing the service)

## Overview of Acacia metaprogram
As with all examples the metaprogram file [meta.py](examples/firewall/meta.py)
is invoked by the makefile. It is responsible for constructing the subsystems
the example depends on (for firewall this is serial, timer and the firewall
itself), then generating config structs and writing the Microkit XML file.

Config structs are a way to pass system configuration information to Microkit
PDs. They are C structs defined in `config.h` headers. Components that require
system information define a section in their C files for each struct they
require. Acacia creates a python dictionary with the same fields, serialises the
data into a format matching the C struct, then copies the serialised data into
the sections in the component's elf file. See the [Config Struct example
section](#config-struct-example-udp-filter-udp_filterc) for more information on
this.

### Firewall module
The [firewall module](examples/firewall/pyfw/firewall.py) contains the firewall
[subsystem](https://au-ts.github.io/microkit_acacia/subsystems.html). This
module instantiates and connects all firewall components. It is also responsible
for collecting all firewall ConfigStructs and passing them to Acacia via the
`generate_config_structs` method.

### Component files
The `component_*.py` files in the [pyfw](examples/firewall/pyfw/) directory
define a class for each type of firewall component. Each component's class is
responsible for:
1. Creating the protection domain for the component
2. Creating the Microkit resources the component needs
3. Creating the ConfigStructs the component needs

Some Microkit resources are created when the component class is instantiated,
and some require references to *other* components to be created. In this case,
the component class will define a class method. This is most commonly the case
when a component needs to be *connected* to another component, thus memory
regions and channels need to be shared between the components.

Methods for connecting components typically return a ConfigStruct containing the
system configuration information that the other component needs. The
ConfigStruct returned by these methods needs to be added to the caller's config
information. E.g. the router needs to be connected to the webserver, so the
router class contains a method called `connect_webserver`. This method is called
in `firewall.py` as follows:

```py
self.webserver.config["router"] = self.router.connect_webserver(self.webserver)
```

#### component_interface.py
This component class does not correspond to a single firewall component.
Instead, it is a class for all the components required for a single network
interface.

This class will instantiate and connect all the components which are associated
with one network interface (arp components, filters and the sDDF networking
subsystem). In contrast, the `firewall.py` module will instantiate all
*interfaces* as well as components that are *not* associated with a particular
interface (router, webserver and icmp module).

### data_structures.py
Contains the `FirewallDataStructure` class, which is used for creating memory
regions containing types defined in the C files. Most memory regions must hold a
C array of variable length, so to calculate the size of the memory region we
need to know:

1. The size of the types it contains
2. How many of each type (capacity)

The `FirewallDataStructure` class allows you to provide a list of pairs
corresponding to the C types the memory region contains, as well as how many
copies of each type. It also supports specifying an additional number of bytes
the region must hold.

The region size is then calculated using Acacia, which supports searching for
the size of a type defined in an elf file.

### util.py
Contains functions for creating common resources and ConfigStructs used in
many other files.

### interface_config.py & configuration.py
`configuration.py` is where the user can specify details about how the firewall
should be instantiated. All other files will reference this data and use it to
construct the various components.

This includes:
* Network interface information like interface names, IP and MAC addresses and
  subnet masks
* The priority each interface should run at
* Initial filtering rules and routing table routes
* Capacity of data structures
* Which IP filters the firewall has support for, and which filters each
  interface has

`interface_config.py` defines the data class which is used to store
per-interface configuration information.

### Config Struct example: UDP filter (udp_filter.c)
The filter requires information like the virtual address of queues it receives
and transmits packets from/to, what it's initial rules are, etc.

We define a C struct with all the information a filter needs in
[config.h](include/lions/firewall/config.h):

```c
typedef struct fw_filter_config {
    uint8_t interface;
    fw_connection_resource_t router;
    region_resource_t internal_instances;
    region_resource_t external_instances[FW_MAX_INTERFACES];
    uint8_t num_external_instances;
    uint16_t instances_capacity;
    fw_webserver_filter_config_t webserver;
    fw_connection_resource_t icmp_module;
    fw_rule_t initial_rules[FW_MAX_INITIAL_FILTER_RULES];
    uint8_t num_initial_rules;
} fw_filter_config_t;
```

The UDP filter defines a section containing this struct, see
[udp_filter.c](examples/firewall/filters/udp_filter.c)

```c
__attribute__((__section__(".fw_filter_config"))) fw_filter_config_t filter_config;
```

The the filter module invoked by the metaprogram creates this data in the form
of an Acacia `ConfigStruct` which is essentially a wrapper around a dictionary
with some extra information, see
[component_filter.py](examples/firewall/pyfw/component_filter.py)

The fields of the struct are initialised as a dictionary in the class variable
`self.config`. Some of the fields are known at init time, others are filled in
as methods are called.

Once all firewall infrastructure has been created, the
`generate_config_structs()` method is called which returns a list of
ConfigStructs. The firewall subsystem collects all ConfigStructs as a list and
passes them to Acacia. Acacia's ConfigStruct module serialises these structs and
copies them into the corresponding sections of the UDP filter's elf file.

When the UDP filter runs, it has access to the serialised data by accessing the
the `filter_config` variable. (You can find Acacia documentation on how this
work in the Acacia repo, although it is not necessary for you to know the
details).
