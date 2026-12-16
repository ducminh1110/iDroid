// SPDX-License-Identifier: GPL-3.0-or-later

// Used by install-ipa.sh for unsigned app and extension executables only.
#include "../guest/installer/adhoc_sign.h"

int main(int argc, char** argv) {
  if (argc != 4) return 2;
  const char* path = argv[1];
  const char* identifier = argv[2];
  const char* group = argv[3];
  struct AdhocSignInfo info = {identifier, "IDROIDAPPS", NULL, 0, NULL, 0, true};
  uint8_t *xml = NULL, *der = NULL;
  if (!adhoc_app_entitlements_with_group(info.team_id, identifier, group, &xml, &info.ents_xml_len,
                                          &der, &info.ents_der_len))
    return 1;
  info.ents_xml = xml;
  info.ents_der = der;
  enum AdhocSignResult result = adhoc_sign_file_info(path, &info);
  free(xml);
  free(der);
  if (result != ADHOC_SIGN_SIGNED) {
    fprintf(stderr, "Cannot sign %s. The app group option requires unsigned executables.\n", identifier);
    return 1;
  }
  return 0;
}
