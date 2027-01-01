/* SPDX-License-Identifier: MIT */
/* cc panel-p3.c -llcms2 -o panel-p3 && ./panel-p3 J416s-DisplayP3.icc
 * Associate the output with SDR only, on an ASI_J416S_SDR_P3 image.
 * This describes nominal Display P3, not factory or measured calibration. */
#include <lcms2.h>
#include <stdio.h>

int main(int argc, char **argv)
{
    const cmsCIExyY white = {0.3127, 0.3290, 1};
    const cmsCIExyYTRIPLE primaries = {
        {0.68, 0.32, 1}, {0.265, 0.69, 1}, {0.15, 0.06, 1}
    };
    if (argc != 2) {
        fprintf(stderr, "usage: panel-p3 OUTPUT.icc\n");
        return 2;
    }
    cmsHPROFILE srgb = cmsCreate_sRGBProfile();
    if (!srgb)
        return 1;
    cmsToneCurve *trc = cmsReadTag(srgb, cmsSigRedTRCTag);
    cmsToneCurve *curves[] = {trc, trc, trc};
    cmsHPROFILE p3 = trc ? cmsCreateRGBProfile(&white, &primaries, curves) : NULL;
    cmsCloseProfile(srgb);
    if (!p3)
        return 1;
    cmsSetProfileVersion(p3, 2.4);
    cmsMLU *desc = cmsMLUalloc(NULL, 1);
    int ok = desc && cmsMLUsetASCII(desc, "en", "US", "J416s Display P3 SDR (nominal)") &&
             cmsWriteTag(p3, cmsSigProfileDescriptionTag, desc) &&
             cmsSaveProfileToFile(p3, argv[1]);
    if (desc)
        cmsMLUfree(desc);
    cmsCloseProfile(p3);
    return ok ? 0 : 1;
}
