#include "bios_info.h"

#include "bus.h"
#include "md5.h"

static constexpr KnownBios KNOWN_PS1_BIOS[] = {
    {"SCPH-1000 / DTL-H1000 (v1.0)", "1.0", ConsoleRegion::Japan, true,
     BiosFastBootType::Type1, "239665b1a3dade1b5a52c06338011044"},
    {"SCPH-1001 / 5003 / DTL-H1201 / H3001 (v2.2 12/04/95 A)", "2.2",
     ConsoleRegion::America, false, BiosFastBootType::Type1,
     "924e392ed05558ffdb115408c263dccf"},
    {"SCPH-1002 / DTL-H1002 (v2.0 05/10/95 E)", "2.0", ConsoleRegion::Europe,
     false, BiosFastBootType::Type1, "54847e693405ffeb0359c6287434cbef"},
    {"SCPH-1002 / DTL-H1102 (v2.1 07/17/95 E)", "2.1", ConsoleRegion::Europe,
     false, BiosFastBootType::Type1, "417b34706319da7cf001e76e40136c23"},
    {"SCPH-1002 / DTL-H1202 / H3002 (v2.2 12/04/95 E)", "2.2",
     ConsoleRegion::Europe, false, BiosFastBootType::Type1,
     "e2110b8a2b97a8e0b857a45d32f7e187"},
    {"DTL-H1100 (v2.2 03/06/96 D)", "2.2", ConsoleRegion::Japan, true,
     BiosFastBootType::Type1, "ca5cfc321f916756e3f0effbfaeba13b"},
    {"SCPH-3000 / DTL-H1000H (v1.1 01/22/95)", "1.1", ConsoleRegion::Japan,
     true, BiosFastBootType::Type1, "849515939161e62f6b866f6853006780"},
    {"SCPH-1001 / DTL-H1001 (v2.0 05/07/95 A)", "2.0", ConsoleRegion::America,
     false, BiosFastBootType::Type1, "dc2b9bf8da62ec93e868cfd29f0d067d"},
    {"SCPH-3500 (v2.1 07/17/95 J)", "2.1", ConsoleRegion::Japan, true,
     BiosFastBootType::Type1, "cba733ceeff5aef5c32254f1d617fa62"},
    {"SCPH-1001 / DTL-H1101 (v2.1 07/17/95 A)", "2.1", ConsoleRegion::America,
     false, BiosFastBootType::Type1, "da27e8b6dab242d8f91a9b25d80c63b8"},
    {"SCPH-5000 / DTL-H1200 / H3000 (v2.2 12/04/95 J)", "2.2",
     ConsoleRegion::Japan, true, BiosFastBootType::Type1,
     "57a06303dfa9cf9351222dfcbb4a29d9"},
    {"SCPH-5500 (v3.0 09/09/96 J)", "3.0", ConsoleRegion::Japan, true,
     BiosFastBootType::Type1, "8dd7d5296a650fac7319bce665a6a53c"},
    {"SCPH-5501 / 5503 / 7003 (v3.0 11/18/96 A)", "3.0", ConsoleRegion::America,
     false, BiosFastBootType::Type1, "490f666e1afb15b7362b406ed1cea246"},
    {"SCPH-5502 / 5552 (v3.0 01/06/97 E)", "3.0", ConsoleRegion::Europe, false,
     BiosFastBootType::Type1, "32736f17079d0b2b7024407c39bd3050"},
    {"SCPH-7000 / 7500 / 9000 (v4.0 08/18/97 J)", "4.0", ConsoleRegion::Japan,
     true, BiosFastBootType::Type1, "8e4c14f567745eff2f0408c8129f72a6"},
    {"SCPH-7000W (v4.1 11/14/97 A)", "4.1", ConsoleRegion::Japan, false,
     BiosFastBootType::Type1, "b84be139db3ee6cbd075630aa20a6553"},
    {"SCPH-7001 / 7501 / 7503 / 9001 / 9003 / 9903 (v4.1 12/16/97 A)", "4.1",
     ConsoleRegion::America, false, BiosFastBootType::Type1,
     "1e68c231d0896b7eadcad1d7d8e76129"},
    {"SCPH-7002 / 7502 / 9002 (v4.1 12/16/97 E)", "4.1", ConsoleRegion::Europe,
     false, BiosFastBootType::Type1, "b9d9a0286c33dc6b7237bb13cd46fdee"},
    {"SCPH-100 (v4.3 03/11/00 J)", "4.3", ConsoleRegion::Japan, true,
     BiosFastBootType::Type1, "8abc1b549a4a80954addc48ef02c4521"},
    {"SCPH-101 (v4.4 03/24/00 A)", "4.4", ConsoleRegion::America, false,
     BiosFastBootType::Type1, "9a09ab7e49b422c007e6d54d7c49b965"},
    {"SCPH-101 (v4.5 05/25/00 A)", "4.5", ConsoleRegion::America, false,
     BiosFastBootType::Type1, "6e3735ff4c7dc899ee98981385f6f3d0"},
    {"SCPH-102 (v4.4 03/24/00 E)", "4.4", ConsoleRegion::Europe, true,
     BiosFastBootType::Type1, "b10f5e0e3d9eb60e5159690680b1e774"},
    {"SCPH-102 (v4.5 05/25/00 E)", "4.5", ConsoleRegion::Europe, true,
     BiosFastBootType::Type1, "de93caec13d1a141a40a79f5c86168d6"},
    {"SCPH-1000R (v4.5 05/25/00 J)", "4.5", ConsoleRegion::Japan, true,
     BiosFastBootType::Type1, "476d68a94ccec3b9c8303bbd1daf2810"},
};

// md5_hex emits 32 lowercase hex digits and a terminator.
static constexpr iz BIOS_MD5_HEX_LENGTH = 32;

KnownBios const* bios_identify(u8 const* image, iz size) {
  if (!image || size != (iz)BUS_BIOS_SIZE) {
    return nullptr;
  }
  char digest[BIOS_MD5_HEX_LENGTH + 1];
  md5_hex(md5_hash(image, size), digest);
  for (KnownBios const& entry : KNOWN_PS1_BIOS) {
    if (memcmp(digest, entry.md5, BIOS_MD5_HEX_LENGTH) == 0) {
      return &entry;
    }
  }
  return nullptr;
}

KnownBios const* bios_known_table(u32* count) {
  if (count) {
    *count = (u32)countof(KNOWN_PS1_BIOS);
  }
  return KNOWN_PS1_BIOS;
}
