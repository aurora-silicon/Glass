/* SPDX-License-Identifier: MIT */
#include "../AppleBcmBluetoothManifest.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
TestSha256EmptyString(void)
{
    uint8_t digest[APPLE_BCM_BT_SHA256_DIGEST_SIZE];

    AppleBcmBtSha256((const uint8_t *)"", 0, digest);
    assert(AppleBcmBtSha256HexEqual(
        digest,
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
}

static void
TestSha256Abc(void)
{
    uint8_t digest[APPLE_BCM_BT_SHA256_DIGEST_SIZE];

    /* FIPS 180-4 test vector for "abc". */
    AppleBcmBtSha256((const uint8_t *)"abc", 3, digest);
    assert(AppleBcmBtSha256HexEqual(
        digest,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
}

static void
TestSha256BlockBoundaries(void)
{
    /*
     * Independently computed with Python's hashlib (not typed from memory)
     * to exercise the three interesting padding boundaries in
     * AppleBcmBtSha256's single 128-byte scratch buffer: exactly one full
     * block with no trailing data, one byte short of the padding cutover
     * (single final block), and exactly at the cutover (two final blocks).
     */
    uint8_t digest[APPLE_BCM_BT_SHA256_DIGEST_SIZE];
    uint8_t sixtyFourAs[64];
    uint8_t fiftyFiveBs[55];
    uint8_t fiftySixCs[56];

    memset(sixtyFourAs, 'A', sizeof(sixtyFourAs));
    AppleBcmBtSha256(sixtyFourAs, sizeof(sixtyFourAs), digest);
    assert(AppleBcmBtSha256HexEqual(
        digest,
        "d53eda7a637c99cc7fb566d96e9fa109bf15c478410a3f5eb4d4c4e26cd081f6"));

    memset(fiftyFiveBs, 'B', sizeof(fiftyFiveBs));
    AppleBcmBtSha256(fiftyFiveBs, sizeof(fiftyFiveBs), digest);
    assert(AppleBcmBtSha256HexEqual(
        digest,
        "1eed5900533b34bb08a62c072a0b0a67058b181b53a8f6e14d3d88d1d78fbe2b"));

    memset(fiftySixCs, 'C', sizeof(fiftySixCs));
    AppleBcmBtSha256(fiftySixCs, sizeof(fiftySixCs), digest);
    assert(AppleBcmBtSha256HexEqual(
        digest,
        "a128bfac0ede79e3b0b5bb2ee18bb8943374d0512f69bfe2500f07232b2c849c"));
}

static void
TestSha256HexEqualRejectsBadInput(void)
{
    uint8_t digest[APPLE_BCM_BT_SHA256_DIGEST_SIZE] = { 0 };

    assert(!AppleBcmBtSha256HexEqual(digest, "too-short"));
    assert(!AppleBcmBtSha256HexEqual(NULL, "0"));
    assert(!AppleBcmBtSha256HexEqual(digest, NULL));
}

static void
TestVerifyBlobSha256(void)
{
    static const char data[] = "abc";

    assert(AppleBcmBtVerifyBlobSha256(
        (const uint8_t *)data, 3,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    assert(!AppleBcmBtVerifyBlobSha256(
        (const uint8_t *)data, 3,
        "0000000000000000000000000000000000000000000000000000000000000000"));
}

static const char *
SampleManifestJson(void)
{
    static char buffer[4096];
    static const char hashA[] =
        "1111111111111111111111111111111111111111111111111111111111111111";
    static const char hashB[] =
        "2222222222222222222222222222222222222222222222222222222222222222";
    static const char hashC[] =
        "3333333333333333333333333333333333333333333333333333333333333333";
    static const char hashD[] =
        "4444444444444444444444444444444444444444444444444444444444444444";
    static const char hashE[] =
        "5555555555555555555555555555555555555555555555555555555555555555";

    snprintf(
        buffer, sizeof(buffer),
        "{\n"
        "  \"schema_version\": 2,\n"
        "  \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", "
        "\"board_type\": \"apple,tokara\"},\n"
        "  \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", "
        "\"chip\": \"BCM4388\"},\n"
        "  \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", "
        "\"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": "
        "\"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"},\n"
        "  \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"},\n"
        "  \"files\": [\n"
        "    {\"role\": \"wifi_firmware\", \"path\": \"tokara.trx\", "
        "\"source_name\": \"tokara.trx\", \"sha256\": \"%.64s\"},\n"
        "    {\"role\": \"bluetooth_firmware\", \"path\": "
        "\"bt/BCM4388C0_A_B_Tokara_C_D_USI_E.bin\", \"source_name\": "
        "\"BCM4388C0_A_B_Tokara_C_D_USI_E.bin\", \"sha256\": \"%.64s\"},\n"
        "    {\"role\": \"bluetooth_ptb\", \"path\": "
        "\"bt/BCM4388C0_A_B_Tokara_C_D_USI_E.ptb\", \"source_name\": "
        "\"BCM4388C0_A_B_Tokara_C_D_USI_E.ptb\", \"sha256\": \"%.64s\"},\n"
        "    {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": "
        "\"bt/bluetooth-taurus-calibration-bf.bin\", \"source_name\": "
        "\"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"%.64s\"},\n"
        "    {\"role\": \"bluetooth_taurus_calibration\", \"path\": "
        "\"bt/bluetooth-taurus-calibration.bin\", \"source_name\": "
        "\"bluetooth-taurus-calibration.bin\", \"sha256\": \"%.64s\"}\n"
        "  ]\n"
        "}\n",
        hashA, hashB, hashC, hashD, hashE);
    return buffer;
}

static void
TestParseManifestValid(void)
{
    const char *json = SampleManifestJson();
    APPLE_BCM_BT_MANIFEST manifest;

    assert(AppleBcmBtParseManifest(json, strlen(json), &manifest));
    assert(strcmp(manifest.OtpStepping, "c0") == 0);
    assert(strcmp(manifest.OtpVendor, "u") == 0);
    assert(strcmp(manifest.Firmware.Path,
                 "bt/BCM4388C0_A_B_Tokara_C_D_USI_E.bin") == 0);
    assert(strcmp(manifest.Firmware.SourceName,
                 "BCM4388C0_A_B_Tokara_C_D_USI_E.bin") == 0);
    assert(strlen(manifest.Firmware.Sha256Hex) == 64);
    assert(strcmp(manifest.Ptb.Path,
                 "bt/BCM4388C0_A_B_Tokara_C_D_USI_E.ptb") == 0);
    assert(strcmp(manifest.BeamformingCalibration.Path,
                 "bt/bluetooth-taurus-calibration-bf.bin") == 0);
    assert(strcmp(manifest.Calibration.Path,
                 "bt/bluetooth-taurus-calibration.bin") == 0);
}

static void
TestParseManifestRejectsWrongSchemaVersion(void)
{
    static const char json[] = "{\"schema_version\": 1}";
    APPLE_BCM_BT_MANIFEST manifest;

    assert(!AppleBcmBtParseManifest(json, strlen(json), &manifest));
}

static void
TestParseManifestRejectsWrongPci(void)
{
    static char buffer[4096];
    char *marker;
    APPLE_BCM_BT_MANIFEST manifest;

    strncpy(buffer, SampleManifestJson(), sizeof(buffer) - 1);
    buffer[sizeof(buffer) - 1] = '\0';
    marker = strstr(buffer, "14e4:5f72");
    assert(marker != NULL);
    memcpy(marker, "14e4:0000", 9);
    assert(!AppleBcmBtParseManifest(buffer, strlen(buffer), &manifest));
}

static void
TestParseManifestRejectsMissingRole(void)
{
    static const char json[] =
        "{\"schema_version\": 2, \"pci\": {\"bluetooth\": \"14e4:5f72\"}, "
        "\"otp\": {\"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": "
        "\"u\"}, \"files\": []}";
    APPLE_BCM_BT_MANIFEST manifest;

    assert(!AppleBcmBtParseManifest(json, strlen(json), &manifest));
}

static void
TestParseManifestRejectsBadHash(void)
{
    static const char json[] =
        "{\"schema_version\": 2, \"pci\": {\"bluetooth\": \"14e4:5f72\"}, "
        "\"otp\": {\"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": "
        "\"u\"}, \"files\": [{\"role\": \"bluetooth_firmware\", \"path\": "
        "\"a\", \"source_name\": \"a\", \"sha256\": \"not-hex\"}]}";
    APPLE_BCM_BT_MANIFEST manifest;

    assert(!AppleBcmBtParseManifest(json, strlen(json), &manifest));
}

static void
TestParseManifestRejectsNull(void)
{
    APPLE_BCM_BT_MANIFEST manifest;

    assert(!AppleBcmBtParseManifest(NULL, 0, &manifest));
    assert(!AppleBcmBtParseManifest("{}", 2, NULL));
}

static void
TestManifestMatchesOtp(void)
{
    APPLE_BCM_BT_MANIFEST manifest;

    memset(&manifest, 0, sizeof(manifest));
    strcpy(manifest.OtpStepping, "C0");
    strcpy(manifest.OtpVendor, "U");

    assert(AppleBcmBtManifestMatchesOtp(&manifest, "c0", "u"));
    assert(AppleBcmBtManifestMatchesOtp(&manifest, "C0", "U"));
    assert(!AppleBcmBtManifestMatchesOtp(&manifest, "b0", "u"));
    assert(!AppleBcmBtManifestMatchesOtp(&manifest, "c0", "x"));
    assert(!AppleBcmBtManifestMatchesOtp(NULL, "c0", "u"));
}

/*
 * THE REGRESSION THIS FILE EXISTED WITHOUT.
 *
 * MEASURED 2026-07-31 on the J414s: the manifest actually staged at
 * C:\NTASI\wireless is the DEVICE form, whose every per-role "path" is an
 * absolute NT path written in JSON as "\\??\\C:\\NTASI\\wireless\\<name>".
 * This scanner used to `return 0` on the first backslash it saw, so the whole
 * manifest was rejected, ManifestResolved stayed 0, and PrepareHardware
 * stopped at the firmware gate with STATUS_DEVICE_NOT_READY. Every sample in
 * this file used bare or forward-slash paths, so nothing here ever contained
 * an escape and the defect was invisible offline.
 */
static const char *
DeviceFormManifestJson(void)
{
    static char buffer[4096];
    static const char hashA[] =
        "1111111111111111111111111111111111111111111111111111111111111111";
    static const char hashB[] =
        "2222222222222222222222222222222222222222222222222222222222222222";
    static const char hashC[] =
        "3333333333333333333333333333333333333333333333333333333333333333";
    static const char hashD[] =
        "4444444444444444444444444444444444444444444444444444444444444444";

    snprintf(
        buffer, sizeof(buffer),
        "{\n"
        "  \"schema_version\": 2,\n"
        "  \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\"},\n"
        "  \"otp\": {\"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": "
        "\"u\"},\n"
        "  \"files\": [\n"
        "    {\"role\": \"bluetooth_firmware\", \"path\": "
        "\"\\\\??\\\\C:\\\\NTASI\\\\wireless\\\\bt.bin\", \"source_name\": "
        "\"bt.bin\", \"sha256\": \"%.64s\"},\n"
        "    {\"role\": \"bluetooth_ptb\", \"path\": "
        "\"\\\\??\\\\C:\\\\NTASI\\\\wireless\\\\bt.ptb\", \"source_name\": "
        "\"bt.ptb\", \"sha256\": \"%.64s\"},\n"
        "    {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": "
        "\"\\\\??\\\\C:\\\\NTASI\\\\wireless\\\\cal-bf.bin\", "
        "\"source_name\": \"cal-bf.bin\", \"sha256\": \"%.64s\"},\n"
        "    {\"role\": \"bluetooth_taurus_calibration\", \"path\": "
        "\"\\\\??\\\\C:\\\\NTASI\\\\wireless\\\\cal.bin\", \"source_name\": "
        "\"cal.bin\", \"sha256\": \"%.64s\"}\n"
        "  ]\n"
        "}\n",
        hashA, hashB, hashC, hashD);
    return buffer;
}

static void
TestParseManifestAcceptsDeviceFormNtPaths(void)
{
    const char *json = DeviceFormManifestJson();
    APPLE_BCM_BT_MANIFEST manifest;
    APPLE_BCM_BT_MANIFEST_REJECT reject;

    memset(&reject, 0xff, sizeof(reject));
    assert(AppleBcmBtParseManifestEx(json, strlen(json), &manifest, &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectNone);
    assert(reject.Role == AppleBcmBtManifestRoleNone);

    /* The escapes must be DECODED, not carried through literally: this is the
     * exact byte sequence handed to ZwCreateFile. */
    assert(strcmp(manifest.Firmware.Path,
                 "\\??\\C:\\NTASI\\wireless\\bt.bin") == 0);
    assert(strcmp(manifest.Ptb.Path, "\\??\\C:\\NTASI\\wireless\\bt.ptb") == 0);
    assert(strcmp(manifest.BeamformingCalibration.Path,
                 "\\??\\C:\\NTASI\\wireless\\cal-bf.bin") == 0);
    assert(strcmp(manifest.Calibration.Path,
                 "\\??\\C:\\NTASI\\wireless\\cal.bin") == 0);
}

static void
TestParseManifestDecodesEverySupportedEscape(void)
{
    static const char json[] =
        "{\"schema_version\": 2, \"pci\": {\"bluetooth\": \"14e4:5f72\"}, "
        "\"otp\": {\"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": "
        "\"u\"}, \"files\": [{\"role\": \"bluetooth_firmware\", \"path\": "
        "\"a\\\\b\\/c\\\"d\\te\", \"source_name\": \"n\", \"sha256\": "
        "\"1111111111111111111111111111111111111111111111111111111111111111\"}"
        ", {\"role\": \"bluetooth_ptb\", \"path\": \"p\", \"source_name\": "
        "\"n\", \"sha256\": "
        "\"2222222222222222222222222222222222222222222222222222222222222222\"}"
        ", {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"q\", "
        "\"source_name\": \"n\", \"sha256\": "
        "\"3333333333333333333333333333333333333333333333333333333333333333\"}"
        ", {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"r\", "
        "\"source_name\": \"n\", \"sha256\": "
        "\"4444444444444444444444444444444444444444444444444444444444444444\"}"
        "]}";
    APPLE_BCM_BT_MANIFEST manifest;

    assert(AppleBcmBtParseManifest(json, strlen(json), &manifest));
    /* A '"' inside a value must NOT be read as the end of the string, and
     * must not shift the enclosing object's boundary either. */
    assert(strcmp(manifest.Firmware.Path, "a\\b/c\"d\te") == 0);
    assert(strcmp(manifest.Ptb.Path, "p") == 0);
}

static void
TestParseManifestStillRejectsUnknownEscapes(void)
{
    /* \u is the one escape the scanner refuses: nothing in this schema is
     * non-ASCII and a half-implemented \u would be worse than none. */
    static const char json[] =
        "{\"schema_version\": 2, \"pci\": {\"bluetooth\": \"14e4:5f72\"}, "
        "\"otp\": {\"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": "
        "\"u\"}, \"files\": [{\"role\": \"bluetooth_firmware\", \"path\": "
        "\"a\\u0041b\", \"source_name\": \"n\", \"sha256\": "
        "\"1111111111111111111111111111111111111111111111111111111111111111\"}"
        "]}";
    APPLE_BCM_BT_MANIFEST manifest;
    APPLE_BCM_BT_MANIFEST_REJECT reject;

    assert(!AppleBcmBtParseManifestEx(json, strlen(json), &manifest, &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectRolePath);
    assert(reject.Role == AppleBcmBtManifestRoleFirmware);
}

static void
TestParseManifestNamesEverySubCause(void)
{
    APPLE_BCM_BT_MANIFEST manifest;
    APPLE_BCM_BT_MANIFEST_REJECT reject;
    static char buffer[4096];
    char *marker;

    /*
     * The whole point of the Ex form: five distinct defects used to arrive as
     * one "returns 0", and telling them apart cost an offline source audit.
     */
    assert(!AppleBcmBtParseManifestEx(NULL, 0, &manifest, &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectBadArguments);

    assert(!AppleBcmBtParseManifestEx("{\"schema_version\": 1}", 21, &manifest,
                                      &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectSchemaVersion);

    strncpy(buffer, SampleManifestJson(), sizeof(buffer) - 1);
    buffer[sizeof(buffer) - 1] = '\0';
    marker = strstr(buffer, "14e4:5f72");
    assert(marker != NULL);
    memcpy(marker, "14e4:0000", 9);
    assert(!AppleBcmBtParseManifestEx(buffer, strlen(buffer), &manifest,
                                      &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectPciBluetooth);

    strncpy(buffer, SampleManifestJson(), sizeof(buffer) - 1);
    buffer[sizeof(buffer) - 1] = '\0';
    marker = strstr(buffer, "bluetooth_stepping");
    assert(marker != NULL);
    memcpy(marker, "bluetooth_stepXing", 18);
    assert(!AppleBcmBtParseManifestEx(buffer, strlen(buffer), &manifest,
                                      &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectOtpStepping);

    strncpy(buffer, SampleManifestJson(), sizeof(buffer) - 1);
    buffer[sizeof(buffer) - 1] = '\0';
    marker = strstr(buffer, "bluetooth_taurus_calibration\", \"path");
    assert(marker != NULL);
    memcpy(marker, "bluetooth_taurus_calibratioX", 28);
    assert(!AppleBcmBtParseManifestEx(buffer, strlen(buffer), &manifest,
                                      &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectRoleAbsent);
    assert(reject.Role == AppleBcmBtManifestRoleCalibration);

    /* Every reason and role has a name, and none of them is "unknown". */
    for (unsigned reason = 0; reason <= AppleBcmBtManifestRejectRoleSha256;
         reason++)
        assert(strcmp(AppleBcmBtManifestRejectReasonName((uint8_t)reason),
                     "unknown") != 0);
    for (unsigned role = 0; role <= AppleBcmBtManifestRoleCalibration; role++)
        assert(strcmp(AppleBcmBtManifestRoleName((uint8_t)role), "unknown") !=
               0);
    assert(strcmp(AppleBcmBtManifestRejectReasonName(200), "unknown") == 0);
    assert(strcmp(AppleBcmBtManifestRoleName(200), "unknown") == 0);
}

static void
TestManifestPathIsAbsolute(void)
{
    /* The decision that keeps the driver from concatenating an absolute NT
     * path onto the package directory (which produced
     * "\??\C:\NTASI\wireless\??\C:\NTASI\wireless\<name>" on the J414s). */
    assert(AppleBcmBtManifestPathIsAbsolute("\\??\\C:\\NTASI\\wireless\\a.bin"));
    assert(AppleBcmBtManifestPathIsAbsolute("\\Device\\HarddiskVolume3\\a.bin"));
    assert(!AppleBcmBtManifestPathIsAbsolute("tokara.trx"));
    assert(!AppleBcmBtManifestPathIsAbsolute("bt/tokara.trx"));
    assert(!AppleBcmBtManifestPathIsAbsolute("\\tokara.trx"));
    assert(!AppleBcmBtManifestPathIsAbsolute("\\??"));
    assert(!AppleBcmBtManifestPathIsAbsolute("\\Device"));
    assert(!AppleBcmBtManifestPathIsAbsolute(""));
    assert(!AppleBcmBtManifestPathIsAbsolute(NULL));
}

/* ------------------------------------------------------------------ *
 * FirmwarePackagePath normalisation.
 *
 * THE DEFECT THIS COVERS.
 *
 * AppleBcmBluetooth is the only consumer in the wireless pair that
 * CONCATENATES onto a registry-supplied path: it reads a DIRECTORY from the
 * driver software key and builds "<directory>\manifest.json" itself, where
 * AppleBcmWifi reads a whole file path and opens it verbatim. Nothing checked
 * the shape of that directory before splicing onto it, and three different
 * legal-looking values produce a name the object manager cannot resolve:
 *
 *   - a value whose reported length includes the REG_SZ terminator, which
 *     yields "\??\C:\NTASI\wireless<NUL>\manifest.json". Whether KMDF reports
 *     that length is not stated by the API contract, and -- this is why it
 *     stayed invisible -- a %wZ log line of the broken name prints EXACTLY the
 *     same characters as the correct one, because printing stops at the NUL;
 *   - a value with a trailing separator, which yields "...\\manifest.json";
 *   - a Win32-form value "C:\NTASI\wireless", which cannot be opened by
 *     ZwCreateFile with no RootDirectory at all -- and which is precisely the
 *     directory tools/make-j414s-wireless-device-manifest.py's install .cmd
 *     copies the payload into, so it is the value an operator will type.
 * ------------------------------------------------------------------ */

/* Widens an ASCII literal into UTF-16 code units. Returns the count WITHOUT a
 * terminator, so a caller can decide whether to include one -- which is the
 * whole question under test. */
static size_t
WidenAscii(uint16_t *Out, size_t OutCount, const char *Ascii)
{
    size_t i;

    for (i = 0; Ascii[i] != '\0'; i++) {
        assert(i < OutCount);
        Out[i] = (uint16_t)(unsigned char)Ascii[i];
    }
    return i;
}

static void
TestNormalizeTrimsTheRegSzTerminator(void)
{
    uint16_t path[64];
    size_t length = WidenAscii(path, 64, "\\??\\C:\\NTASI\\wireless");
    uint8_t flags = 0xffu;

    /* Exactly what the driver would see if WdfRegistryQueryString reported the
     * terminator inside Length: 21 characters plus a NUL. */
    assert(length == 21);
    path[length++] = 0u;
    assert(AppleBcmBtNormalizePackageDirectory(path, length, &flags) == 21);
    assert((flags & AppleBcmBtPackagePathFlagTrailingNulTrimmed) != 0);
    assert((flags & AppleBcmBtPackagePathFlagNtObjectForm) != 0);
    assert((flags & AppleBcmBtPackagePathFlagTrailingSeparatorTrimmed) == 0);
    assert((flags & AppleBcmBtPackagePathFlagEmpty) == 0);

    /* And the join it feeds is then NUL-free, which is the property that
     * actually decides whether ZwCreateFile can resolve the name. */
    {
        uint16_t joined[64];
        size_t joinedLength = 21;
        size_t i;

        memcpy(joined, path, 21 * sizeof(uint16_t));
        joinedLength += WidenAscii(&joined[21], 64 - 21, "\\manifest.json");
        for (i = 0; i < joinedLength; i++)
            assert(joined[i] != 0u);
        assert(joinedLength == 21 + 14);
    }
}

static void
TestNormalizeLeavesACleanValueAlone(void)
{
    uint16_t path[64];
    size_t length = WidenAscii(path, 64, "\\??\\C:\\NTASI\\wireless");
    uint8_t flags = 0xffu;

    assert(AppleBcmBtNormalizePackageDirectory(path, length, &flags) == length);
    assert(flags == (uint8_t)AppleBcmBtPackagePathFlagNtObjectForm);
}

static void
TestNormalizeTrimsATrailingSeparatorAndTerminatorTogether(void)
{
    uint16_t path[64];
    size_t length = WidenAscii(path, 64, "\\??\\C:\\NTASI\\wireless\\");
    uint8_t flags = 0;

    path[length++] = 0u; /* "...wireless\" followed by the REG_SZ terminator */
    assert(AppleBcmBtNormalizePackageDirectory(path, length, &flags) == 21);
    assert((flags & AppleBcmBtPackagePathFlagTrailingNulTrimmed) != 0);
    assert((flags & AppleBcmBtPackagePathFlagTrailingSeparatorTrimmed) != 0);
    assert((flags & AppleBcmBtPackagePathFlagNtObjectForm) != 0);
}

static void
TestNormalizeRejectsTheWin32Form(void)
{
    uint16_t path[64];
    size_t length = WidenAscii(path, 64, "C:\\NTASI\\wireless");
    uint8_t flags = 0;

    /* The exact value the generator's install .cmd copies files to. It is a
     * perfectly good Win32 path and cannot be opened from kernel mode. */
    assert(AppleBcmBtNormalizePackageDirectory(path, length, &flags) == length);
    assert((flags & AppleBcmBtPackagePathFlagNtObjectForm) == 0);
    assert((flags & AppleBcmBtPackagePathFlagEmpty) == 0);
}

static void
TestNormalizeAcceptsDeviceForm(void)
{
    uint16_t path[64];
    size_t length = WidenAscii(path, 64, "\\Device\\HarddiskVolume3\\NTASI");
    uint8_t flags = 0;

    assert(AppleBcmBtNormalizePackageDirectory(path, length, &flags) == length);
    assert((flags & AppleBcmBtPackagePathFlagNtObjectForm) != 0);
}

static void
TestNormalizeRejectsNearMissPrefixes(void)
{
    static const char *const kNearMisses[] = {
        "\\??", "\\??x", "\\Device", "\\DosDevices\\C:\\NTASI", "\\",
        "??\\C:\\NTASI",
    };
    size_t i;

    for (i = 0; i < sizeof(kNearMisses) / sizeof(kNearMisses[0]); i++) {
        uint16_t path[64];
        size_t length = WidenAscii(path, 64, kNearMisses[i]);
        uint8_t flags = 0;

        (void)AppleBcmBtNormalizePackageDirectory(path, length, &flags);
        assert((flags & AppleBcmBtPackagePathFlagNtObjectForm) == 0);
    }
}

static void
TestNormalizeReportsEmpty(void)
{
    uint16_t path[8];
    uint8_t flags = 0;

    assert(AppleBcmBtNormalizePackageDirectory(path, 0, &flags) == 0);
    assert((flags & AppleBcmBtPackagePathFlagEmpty) != 0);

    /* A REG_SZ holding only the terminator: present, and useless. That must be
     * distinguishable from "no value at all", which is a different repair. */
    path[0] = 0u;
    flags = 0;
    assert(AppleBcmBtNormalizePackageDirectory(path, 1, &flags) == 0);
    assert((flags & AppleBcmBtPackagePathFlagEmpty) != 0);
    assert((flags & AppleBcmBtPackagePathFlagTrailingNulTrimmed) != 0);
    assert((flags & AppleBcmBtPackagePathFlagNtObjectForm) == 0);

    path[0] = (uint16_t)'\\';
    path[1] = (uint16_t)'\\';
    flags = 0;
    assert(AppleBcmBtNormalizePackageDirectory(path, 2, &flags) == 0);
    assert((flags & AppleBcmBtPackagePathFlagEmpty) != 0);
    assert((flags & AppleBcmBtPackagePathFlagTrailingSeparatorTrimmed) != 0);
}

static void
TestNormalizeNullSafety(void)
{
    uint8_t flags = 0xffu;

    assert(AppleBcmBtNormalizePackageDirectory(NULL, 0, &flags) == 0);
    assert(flags == 0);
    /* Flags is optional. */
    assert(AppleBcmBtNormalizePackageDirectory(NULL, 0, NULL) == 0);
}

static void
TestParseManifestForMultiplePciVariants(void)
{
    char buffer[2048];
    char *marker;
    APPLE_BCM_BT_MANIFEST manifest;
    APPLE_BCM_BT_MANIFEST_REJECT reject;

    /* BCM4378 (M1: 14e4:5f69) */
    strcpy(buffer, SampleManifestJson());
    marker = strstr(buffer, "14e4:5f72");
    assert(marker != NULL);
    memcpy(marker, "14e4:5f69", 9);
    assert(AppleBcmBtParseManifestForPciEx(buffer, strlen(buffer), "14e4:5f69",
                                           &manifest, &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectNone);
    assert(!AppleBcmBtParseManifestForPciEx(buffer, strlen(buffer), "14e4:5f72",
                                            &manifest, &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectPciBluetooth);

    /* BCM4387 (M2: 14e4:5f71) */
    memcpy(marker, "14e4:5f71", 9);
    assert(AppleBcmBtParseManifestForPciEx(buffer, strlen(buffer), "14e4:5f71",
                                           &manifest, &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectNone);
    assert(!AppleBcmBtParseManifestForPciEx(buffer, strlen(buffer), "14e4:5f69",
                                            &manifest, &reject));
    assert(reject.Reason == AppleBcmBtManifestRejectPciBluetooth);
}

int
main(void)
{
    TestSha256EmptyString();
    TestSha256Abc();
    TestSha256BlockBoundaries();
    TestSha256HexEqualRejectsBadInput();
    TestVerifyBlobSha256();
    TestParseManifestValid();
    TestParseManifestRejectsWrongSchemaVersion();
    TestParseManifestRejectsWrongPci();
    TestParseManifestRejectsMissingRole();
    TestParseManifestRejectsBadHash();
    TestParseManifestRejectsNull();
    TestManifestMatchesOtp();
    TestParseManifestAcceptsDeviceFormNtPaths();
    TestParseManifestDecodesEverySupportedEscape();
    TestParseManifestStillRejectsUnknownEscapes();
    TestParseManifestNamesEverySubCause();
    TestManifestPathIsAbsolute();
    TestNormalizeTrimsTheRegSzTerminator();
    TestNormalizeLeavesACleanValueAlone();
    TestNormalizeTrimsATrailingSeparatorAndTerminatorTogether();
    TestNormalizeRejectsTheWin32Form();
    TestNormalizeAcceptsDeviceForm();
    TestNormalizeRejectsNearMissPrefixes();
    TestNormalizeReportsEmpty();
    TestNormalizeNullSafety();
    TestParseManifestForMultiplePciVariants();
    return 0;
}
