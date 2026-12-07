#include <stdio.h>
#include <string.h>

#include "apn_table.h"

static int failures;
#define CHECK_STR(name, got, want)                                              \
  do {                                                                          \
    const char *g_ = (got), *w_ = (want);                                       \
    if ((g_ == NULL) != (w_ == NULL) || (g_ && strcmp(g_, w_))) {               \
      printf("FAIL %s: got [%s] want [%s]\n", name, g_ ? g_ : "(null)", w_ ? w_ : "(null)"); \
      failures++;                                                               \
    }                                                                           \
  } while (0)

int main(void) {
  char plmn[8];
  CHECK_STR("3 HK", apn_table_find("454031234567890", plmn, sizeof(plmn)), "mobile.three.com.hk");
  CHECK_STR("3 HK plmn", plmn, "45403");
  CHECK_STR("CSL", apn_table_find("454001234567890", plmn, sizeof(plmn)), "mobile");
  CHECK_STR("3 UK", apn_table_find("234201234567890", plmn, sizeof(plmn)), "three.co.uk");
  CHECK_STR("3-digit MNC", apn_table_find("310260123456789", plmn, sizeof(plmn)), "fast.t-mobile.com");
  CHECK_STR("3-digit MNC plmn", plmn, "310260");
  CHECK_STR("unknown", apn_table_find("999991234567890", plmn, sizeof(plmn)), NULL);
  CHECK_STR("unknown plmn", plmn, "99999");
  CHECK_STR("empty imsi", apn_table_find("", plmn, sizeof(plmn)), NULL);
  if (failures) {
    printf("%d failure(s)\n", failures);
    return 1;
  }
  printf("apn: all passed\n");
  return 0;
}
