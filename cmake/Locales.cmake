set(PARTY_METER_LOCALES "${PARTY_METER_SOURCE}/locales")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${PARTY_METER_LOCALES}/en.json" "${PARTY_METER_LOCALES}/zh.json")
file(READ "${PARTY_METER_LOCALES}/en.json" PARTY_METER_EN)
file(READ "${PARTY_METER_LOCALES}/zh.json" PARTY_METER_ZH)
# MSVC limits the size of each literal token. Keep the original JSON newlines.
string(REPLACE "\n" "\n)PARTYMETER\"\nR\"PARTYMETER(" PARTY_METER_EN_CPP "${PARTY_METER_EN}")
string(REPLACE "\n" "\n)PARTYMETER\"\nR\"PARTYMETER(" PARTY_METER_ZH_CPP "${PARTY_METER_ZH}")
configure_file("${PARTY_METER_SOURCE}/src/LocaleData.h.in" "${CMAKE_CURRENT_BINARY_DIR}/LocaleData.h" @ONLY)
