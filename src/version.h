#ifndef VERSION_H
#define VERSION_H

#define PSDM_NAME    "PS5 Download Manager"
/* Test builds pass their own label and number (make -f tools/mk/ps5.mk VERSION=... BUILD_NUM=...) */
#ifndef PSDM_VERSION
#define PSDM_VERSION "2.1.0"
#endif
#ifndef PSDM_BUILD
#define PSDM_BUILD   68
#endif

/* Not 8095 (Dump Forge), 8105 (OmniPad), 8090 (HearBridge) nor 8120 (BlueBird) */
#define PSDM_PORT    8130

#endif /* VERSION_H */
