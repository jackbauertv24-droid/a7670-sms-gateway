// The data APN for a mobile network, from Android's carrier database (see
// tools/gen_apn_table.sh). Pure C, unit-tested on the host.
#pragma once
#include <stddef.h>

// Looks up the SIM's home network by the start of its IMSI (MCC + MNC).
// Returns the APN, or NULL if the network is not listed. Writes the network
// code (5 or 6 digits; 5 if unknown) into plmn.
const char *apn_table_find(const char *imsi, char *plmn, size_t cap);
