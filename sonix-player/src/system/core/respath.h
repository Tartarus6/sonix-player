#ifndef RESPATH_H
#define RESPATH_H

// Root of the resource tree. Absolute on the device, relative to the working
// directory on the host.
#ifdef HOST_BUILD
// NOTE: R1 is just used as an arbitrary default
// TODO: make this path more robust, so that it can be run from various directories
#define RESOURCE_DIR "../assets/R1/usr/resource"
#else
#define RESOURCE_DIR "/usr/resource"
#endif

#define SONIX_RESOURCE_DIR RESOURCE_DIR "/sonix"

#endif /* RESPATH_H */
