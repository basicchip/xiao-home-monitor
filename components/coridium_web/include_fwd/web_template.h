// Forwarder so the generated web_symtab.c (which does #include "web_template.h")
// finds the shared header WITHOUT putting CMSIS/wifi on this component's
// include path -- CMSIS/wifi holds the RP2350's lwipopts.h, which must never
// shadow ESP-IDF's.
#include "../../../shared/web_template.h"
