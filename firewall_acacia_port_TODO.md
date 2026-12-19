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
