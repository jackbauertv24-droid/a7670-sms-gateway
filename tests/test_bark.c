// Host tests for core/barkfmt.c: Bark notification JSON and push encryption
// (AES-CBC + PKCS7 + base64, as the Bark iOS app decrypts it).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aes_ref.h"
#include "barkfmt.h"

static int failures;
#define CHECK(label, cond)        \
  do {                            \
    if (!(cond)) {                \
      printf("FAIL %s\n", label); \
      failures++;                 \
    }                             \
  } while (0)

static void hex(const unsigned char *b, int n, char *out) {
  for (int i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]);
}

int main(void) {
  // The reference AES itself: FIPS-197 Appendix C.1 (AES-128) and C.3 (AES-256).
  unsigned char key[32], blk[16];
  char h[33];
  for (int i = 0; i < 32; i++) key[i] = (unsigned char)i;
  aes_ref_t a;
  static const unsigned char pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                       0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
  aes_ref_init(&a, key, 16);
  memcpy(blk, pt, 16);
  aes_ref_block(&a, blk);
  hex(blk, 16, h);
  CHECK("fips-197 aes-128", !strcmp(h, "69c4e0d86a7b0430d8cdb78070b4c55a"));
  aes_ref_init(&a, key, 32);
  memcpy(blk, pt, 16);
  aes_ref_block(&a, blk);
  hex(blk, 16, h);
  CHECK("fips-197 aes-256", !strcmp(h, "8ea2b7ca516745bfeafc49904b496089"));

  // The example in Bark's docs (docs/en-us/encryption.md): AES-128-CBC,
  // key "1234567890123456", iv "1111111111111111".
  aes_ref_init(&a, (const unsigned char *)"1234567890123456", 16);
  char *c = bark_encrypt_cbc("{\"body\": \"test\", \"sound\": \"birdsong\"}", "1111111111111111", aes_ref_block, &a);
  CHECK("bark docs example", c && !strcmp(c, "d3QhjQjP5majvNt5CjsvFWwqqj2gKl96RFj5OO+u6ynTt7lkyigDYNA3abnnCLpr"));
  free(c);

  // PKCS7: a 16-byte message gets a whole block of padding (2 blocks -> 44 base64 chars).
  aes_ref_init(&a, (const unsigned char *)"0123456789abcdef0123456789abcdef", 32);
  c = bark_encrypt_cbc("0123456789abcdef", "ABCDEFGHIJKLMNOP", aes_ref_block, &a);
  CHECK("pkcs7 full block", c && strlen(c) == 44);
  free(c);
  c = bark_encrypt_cbc("", "ABCDEFGHIJKLMNOP", aes_ref_block, &a);
  CHECK("pkcs7 empty", c && strlen(c) == 24);
  free(c);

  char *f = bark_form("ab+/c=", "AB/CDEFGHIJKLMN+");
  CHECK("form", f && !strcmp(f, "ciphertext=ab%2B%2Fc%3D&iv=AB%2FCDEFGHIJKLMN%2B"));
  free(f);

  fwd_item_t sms = {.kind = "sms", .from = "HSBC", .text = "Your code is 123456", .when = "2026-12-08 01:00",
                    .sent = "", .code = "123456", .device = "SMSGateway-76A5"};
  char *j = bark_json(&sms);
  CHECK("json sms", j && !strcmp(j, "{\"title\":\"SMS from HSBC: code 123456\",\"body\":\"Code 123456\\nYour code is 123456\\n2026-12-08 01:00\",\"group\":\"SMS\",\"copy\":\"123456\",\"autoCopy\":\"1\",\"level\":\"timeSensitive\"}"));
  if (j && failures) printf("%s\n", j);
  free(j);
  fwd_item_t ev = {.kind = "event", .from = "", .text = "Battery low", .when = "", .sent = "", .device = "GW"};
  j = bark_json(&ev);
  CHECK("json event", j && !strcmp(j, "{\"title\":\"[GW] Battery low\",\"body\":\"Battery low\",\"group\":\"GW\"}"));
  free(j);

  if (failures) {
    printf("%d failure(s)\n", failures);
    return 1;
  }
  printf("bark: all passed\n");
  return 0;
}
