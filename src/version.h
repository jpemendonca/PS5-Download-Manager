#ifndef VERSION_H
#define VERSION_H

#define PSDM_NAME    "PS5 Download Manager"
/* Test builds pass their own label and number (make -f tools/mk/ps5.mk VERSION=... BUILD_NUM=...) */
#ifndef PSDM_VERSION
#define PSDM_VERSION "2.2.0"
#endif
#ifndef PSDM_BUILD
#define PSDM_BUILD   79
#endif

/* Not 8095 (Dump Forge), 8105 (OmniPad), 8090 (HearBridge) nor 8120 (BlueBird) */
#define PSDM_PORT    8130
/* Where the PS5's installer reads a package that is still arriving. Only the console itself reaches it. */
#define PSDM_STREAM_PORT 8131

#endif /* VERSION_H */
