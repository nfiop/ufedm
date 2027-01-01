# Planned features

## Static vs Dynamic mode

There would be a new work mode for this module.

### Static mode (legacy mode, **deprecated**)

In static mode, we simply use the kernel module as it used to be -
It generates static proxy MTD nodes based on what is available when the
module is inserted.

This is particularly useful in mostly-static setups, such as development
boards, etc.

I might keep it as a separate branch, and eventually retire this mode.

### Dynamic mode

In dynamic mode, no proxy MTD nodes are created automatically.

Instead, we generate them ourselves, for multiple purposes -
 - Regular proxy MTDs can be created to serve the same purpose of proxy
   MTDs in static mode.

 - Virtual proxy MTDs can be created for cases where there's no physical-backed
   MTD on the machine.

   It should be useful later on when `ufedm-server` is completed, and a
   `ufedm-client` program is written to serve as a connector on a host
   machine. In such case, the client will connect to the target machine
   which runs the ufedm-server, and any I/O transcation on the host machine
   will be intercepted by the proxy MTD and translated to a network request
   to the server.

   For target machines with old kernels, ufedm might not be appropriate, so
   in such case, ufedm-server can spawn user-emulated proxy MTDs and redirect
   I/O to an underlying physical MTD instead.


I also thought about creating Local-passthrough proxy MTDs which can be created dynamically too - these nodes are simply a proxy that doesn't involve userspace processing on the local machine.

However, it is really becomes just a "raw"-access MTD then, with no actual justification.

`ufedm-server` can then just open a raw MTD and handle it instead.

In dynamic mode, a special device node called /dev/ufedm_proxy_ctl which is reponsible for 2 roles -
  1. Creating and destroying of proxy MTDs
  2. Be an auxiliary communication channel for requests to proxy MTDs. Checking and
     marking of bad blocks already works this way, block erasure on virtual
     proxy MTDs should follow.

### Static vs Dynamic mode - Use cases & examples

Static mode is useful on machines that there would be no need for hotplug
or hotswap of NAND flash devices.

Dynamic mode is useful in many other cases:
 - MTD passthrough over the network
    - In particular, a scenario of flashing a NAND flash memory over
      the network, where the target device boots with `ufedm-server` to
      expose its NAND flash device easily.
 - Handling of hotpluggable-native bus adapters
 - Benchmarks (in MTD local-passthrough or virtual proxy MTDs)
