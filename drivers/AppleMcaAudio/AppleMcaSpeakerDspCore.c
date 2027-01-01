/* SPDX-License-Identifier: MIT */
/*
 * Calibrated fixed-point 6-speaker DSP chain for Apple Silicon MacBooks.
 *
 * Provenance (both MIT-licensed, compatible with this tree; see LICENSES.md):
 *   - Psychoacoustic bass enhancement algorithm: clean fixed-point port of
 *     chadmed/bankstown (commit 8e6f96f06d0e51c2a1dc513cf2fdf57ab32a2a64,
 *     Copyright 2023 James Calligeros, MIT).
 *   - Per-model acoustic voicing targets, Bankstown parameters, and multiband
 *     woofer dynamics thresholds: fitted from UMIK-1 calibrations in
 *     AsahiLinux/asahi-audio v4.2 (commit
 *     f5b118a8a2fb150b145cb667b4738cdab0304eb0, Copyright The Asahi Linux
 *     Contributors, MIT).
 *
 * Pure C11 integer arithmetic (Q37.26 signal, Q2.28 coefficients), zero
 * floating-point registers, safe at DISPATCH_LEVEL.
 */

#include "AppleMcaSpeakerDspCore.h"

#define NTASI_DSP_SIG_SHIFT    26
#define NTASI_DSP_UNITY        ((int64_t)1 << NTASI_DSP_SIG_SHIFT) /* 67108864 */
#define NTASI_DSP_Q28_SHIFT    28
#define NTASI_DSP_Q28_ONE      ((int64_t)1 << NTASI_DSP_Q28_SHIFT) /* 268435456 */
#define NTASI_DSP_Q28_HALF     ((int64_t)1 << (NTASI_DSP_Q28_SHIFT - 1))

/* tanh LUT covers [0.0, 4.0] in 128 intervals of width 1/32 (2^21 in Q26). */
#define NTASI_DSP_TANH_MAX_X   (4LL * NTASI_DSP_UNITY)
#define NTASI_DSP_TANH_STEP_SH 21
#define NTASI_DSP_TANH_FRAC_MK ((1LL << NTASI_DSP_TANH_STEP_SH) - 1LL)

/* Dynamics gain LUTs cover [0.5, 4.5] in 64 intervals of width 1/16 (2^22 in Q26). */
#define NTASI_DSP_LUT_MIN_E    (NTASI_DSP_UNITY >> 1) /* 0.5 */
#define NTASI_DSP_LUT_SPAN_E   (4LL * NTASI_DSP_UNITY)
#define NTASI_DSP_LUT_MAX_E    (NTASI_DSP_LUT_MIN_E + NTASI_DSP_LUT_SPAN_E) /* 4.5 */
#define NTASI_DSP_LUT_STEP_SH  22
#define NTASI_DSP_LUT_FRAC_MK  ((1LL << NTASI_DSP_LUT_STEP_SH) - 1LL)

/* Final soft-clipper knee: transparent below 0.94 (-0.54 dBFS), smooth tanh
 * asymptote to +-1.0 above 0.94 so transients never hard-clip. */
#define NTASI_DSP_SC_THRESH    63082332LL  /* 0.94 * 2^26 */
#define NTASI_DSP_SC_HEADROOM  4026532LL   /* 0.06 * 2^26 */

/* Envelope attack/release alphas at 48 kHz (Q2.28). */
#define NTASI_DSP_ALPHA_ATT_1MS     5534554LL
#define NTASI_DSP_ALPHA_ATT_025MS   21462914LL
#define NTASI_DSP_ALPHA_REL_100MS   55918LL
#define NTASI_DSP_ALPHA_REL_60MS    93191LL

struct ntasi_dsp_bq_coeffs {
    int64_t b0;
    int64_t b1;
    int64_t b2;
    int64_t a1;
    int64_t a2;
};

struct ntasi_dsp_bankstown_cfg {
    struct ntasi_dsp_bq_coeffs hp_floor;
    struct ntasi_dsp_bq_coeffs lp_ceil;
    struct ntasi_dsp_bq_coeffs hp_final;
    struct ntasi_dsp_bq_coeffs lp_clamp;
    int64_t sat_second;
    int64_t sat_third;
    int64_t scale_second;
    int64_t scale_third;
};

struct ntasi_dsp_profile_cfg {
    bool has_bankstown;
    struct ntasi_dsp_bankstown_cfg bankstown;
    size_t woofer_stages;
    const struct ntasi_dsp_bq_coeffs *woofer;
    size_t tweeter_stages;
    const struct ntasi_dsp_bq_coeffs *tweeter;
    bool has_dynamics;
    struct ntasi_dsp_bq_coeffs bp_lp;
    struct ntasi_dsp_bq_coeffs bp_hp;
    const int32_t *bp_lut;
    const int32_t *w_lim_lut;
    const int32_t *t_lim_lut;
};

/* 129-entry Q2.28 lookup table for tanh(x) on [0.0, 4.0], step 1/32. */
static const int32_t ntasi_dsp_tanh_lut[129] = {
             0,    8385878,   16755405,   25092354,   33380755,   41605007,   49750002,   57801224,
      65744853,   73567848,   81258024,   88804118,   96195832,  103423877,  110479996,  117356971,
     124048630,  130549831,  136856441,  142965311,  148874229,  154581884,  160087807,  165392326,
     170496499,  175402059,  180111353,  184627277,  188953222,  193093006,  197050823,  200831186,
     204438875,  207878883,  211156380,  214276658,  217245102,  220067148,  222748254,  225293868,
     227709406,  230000223,  232171602,  234228729,  236176681,  238020417,  239764762,  241414403,
     242973884,  244447596,  245839779,  247154516,  248395736,  249567210,  250672557,  251715239,
     252698572,  253625720,  254499706,  255323409,  256099574,  256830813,  257519607,  258168317,
     258779183,  259354331,  259895777,  260405431,  260885104,  261336508,  261761264,  262160907,
     262536886,  262890571,  263223257,  263536167,  263830454,  264107207,  264367456,  264612168,
     264842259,  265058591,  265261975,  265453179,  265632922,  265801886,  265960711,  266109999,
     266250317,  266382202,  266506155,  266622651,  266732135,  266835026,  266931720,  267022587,
     267107977,  267188218,  267263619,  267334471,  267401048,  267463606,  267522388,  267577619,
     267629515,  267678276,  267724090,  267767136,  267807580,  267845579,  267881281,  267914824,
     267946339,  267975948,  268003766,  268029901,  268054455,  268077523,  268099195,  268119556,
     268138685,  268156656,  268173540,  268189401,  268204302,  268218302,  268231453,  268243809,
     268255416,
};

/* 65-entry Q2.28 soft-knee compressor gain LUTs over env in [0.5, 4.5]. */
static const int32_t ntasi_dsp_bp_lut_j314[65] = {
     268435456,  268435456,  268435456,  267416059,  262875564,  255638373,  247650056,  240434646,
     233875505,  227877217,  222362849,  217269569,  212545481,  208147284,  204038515,  200188219,
     196569918,  193160808,  189941127,  186893650,  184003284,  181256738,  178642255,  176149392,
     173768833,  171492239,  169312122,  167221730,  165214962,  163286284,  161430669,  159643532,
     157920686,  156258294,  154652837,  153101079,  151600034,  150146949,  148739275,  147374652,
     146050888,  144765945,  143517929,  142305069,  141125715,  139978323,  138861449,  137773736,
     136713915,  135680790,  134673239,  133690203,  132730686,  131793746,  130878495,  129984094,
     129109746,  128254701,  127418244,  126599699,  125798423,  125013806,  124245268,  123492256,
     122754245,
};

static const int32_t ntasi_dsp_bp_lut_j316[65] = {
     268435456,  268435456,  268435456,  268435456,  267694327,  263824779,  257408266,  249569620,
     242277820,  235622401,  229515038,  223883730,  218669108,  213821716,  209299974,  205068633,
     201097588,  197360943,  193836287,  190504111,  187347338,  184350950,  181501676,  178787740,
     176198650,  173725023,  171358439,  169091316,  166916806,  164828709,  162821389,  160889717,
     159029010,  157234981,  155503702,  153831558,  152215225,  150651633,  149137946,  147671537,
     146249969,  144870979,  143532462,  142232454,  140969125,  139740764,  138545771,  137382645,
     136249980,  135146456,  134070831,  133021936,  131998672,  130999999,  130024938,  129072564,
     128142000,  127232418,  126343033,  125473101,  124621914,  123788803,  122973129,  122174287,
     121391698,
};

static const int32_t ntasi_dsp_lim_lut_woofer[65] = {
     268435456,  268435456,  268435456,  268435456,  267631797,  263920412,  257896590,  250205594,
     241361923,  231770146,  221744511,  211526196,  201647344,  192670767,  184484266,  176986927,
     170094397,  163735617,  157850287,  152386907,  147301218,  142554972,  138114941,  133952119,
     130041066,  126359381,  122887256,  119607109,  116503284,  113561789,  110770082,  108116888,
     105592039,  103186346,  100891481,   98699877,   96604644,   94599496,   92678684,   90836941,
      89069431,   87371708,   85739675,   84169550,   82657839,   81201308,   79796956,   78442000,
      77133850,   75870096,   74648492,   73466941,   72323483,   71216286,   70143633,   69103915,
      68095622,   67117335,   66167719,   65245518,   64349550,   63478699,   62631911,   61808192,
      61006602,
};

static const int32_t ntasi_dsp_lim_lut_tweeter[65] = {
     268435456,  268435456,  268435456,  268435456,  267968106,  264366167,  257974370,  249572854,
     239790991,  229126617,  217966893,  207240601,  197552960,  188758650,  180738373,  173393265,
     166640686,  160411019,  154645189,  149292741,  144310315,  139660440,  135310563,  131232265,
     127400625,  123793695,  120392070,  117178526,  114137723,  111255954,  108520932,  105921609,
     103448027,  101091181,   98842912,   96695808,   94643118,   92678684,   90796874,   88992527,
      87260906,   85597654,   83998758,   82460514,   80979499,   79552542,   78176705,   76849261,
      75567672,   74329579,   73132779,   71975219,   70854979,   69770263,   68719390,   67700783,
      66712963,   65754539,   64824205,   63920729,   63042954,   62189785,   61360191,   60553197,
      59767883,
};

/* Generic 2-way LR4 fallback (80 Hz woofer subsonic HPF + 2000 Hz crossover). */
static const struct ntasi_dsp_bq_coeffs ntasi_dsp_generic_woofer[4] = {
    { 266455085LL, -532910170LL, 266455085LL, -532895559LL, 264489324LL },
    { 266455085LL, -532910170LL, 266455085LL, -532895559LL, 264489324LL },
    {   3865857LL,    7731714LL,   3865857LL, -438353264LL, 185381237LL },
    {   3865857LL,    7731714LL,   3865857LL, -438353264LL, 185381237LL },
};

static const struct ntasi_dsp_bq_coeffs ntasi_dsp_generic_tweeter[2] = {
    { 223042489LL, -446084978LL, 223042489LL, -438353264LL, 185381237LL },
    { 223042489LL, -446084978LL, 223042489LL, -438353264LL, 185381237LL },
};

/* J314 / J414 / J504 / J514 / J614 (14" MacBook Pro) calibrated cascades. */
static const struct ntasi_dsp_bq_coeffs ntasi_dsp_j314_woofer[12] = {
    { 267691098LL, -535382196LL, 267691098LL, -535380132LL, 266948804LL },
    { 2858380LL, 5716760LL, 2858380LL, -374591890LL, 127150109LL },
    { 3848684LL, 7697368LL, 3848684LL, -397387639LL, 144346917LL },
    { 1714828LL, 3429656LL, 1714828LL, -443052546LL, 181476401LL },
    { 1974808LL, 3949616LL, 1974808LL, -506823381LL, 246287156LL },
    { 275432954LL, -525579929LL, 251005608LL, -525925664LL, 257657371LL },
    { 267818662LL, -531218402LL, 264415715LL, -531218402LL, 263798921LL },
    { 269330398LL, -528665669LL, 261260753LL, -528665669LL, 262155695LL },
    { 267457195LL, -529596905LL, 264687915LL, -529596905LL, 263709654LL },
    { 269146312LL, -530688116LL, 265743068LL, -530688116LL, 266453924LL },
    { 267972722LL, -526340896LL, 264386329LL, -526340896LL, 263923596LL },
    { 271950886LL, -509952235LL, 247374703LL, -509952235LL, 250890133LL },
};

static const struct ntasi_dsp_bq_coeffs ntasi_dsp_j314_tweeter[10] = {
    { 195802899LL, -391605798LL, 195802899LL, -463862248LL, 204902322LL },
    { 309527418LL, 158433186LL, 111220346LL, 203228001LL, 107517493LL },
    { 274113531LL, -499230120LL, 252289378LL, -499230120LL, 257967453LL },
    { 271699314LL, -492867694LL, 258084278LL, -492867694LL, 261348136LL },
    { 249988453LL, -449054231LL, 235666638LL, -449054231LL, 217219635LL },
    { 309378608LL, -446406048LL, 182128292LL, -446406048LL, 223071444LL },
    { 321229966LL, -355369600LL, 200433583LL, -355369600LL, 253228092LL },
    { 230491867LL, -302766587LL, 217211127LL, -302766587LL, 179267538LL },
    { 267600056LL, -132248554LL, 250665086LL, -132248554LL, 249829685LL },
    { 279874224LL, -174794LL, 175874303LL, -174794LL, 187313072LL },
};

/* J316 / J416 / J516 / J616 (16" MacBook Pro) calibrated cascades. */
static const struct ntasi_dsp_bq_coeffs ntasi_dsp_j316_woofer[12] = {
    { 260283503LL, -520567006LL, 260283503LL, -529698188LL, 261315533LL },
    { 265452888LL, -530905776LL, 265452888LL, -530872078LL, 262504017LL },
    { 265905775LL, -531811550LL, 265905775LL, -531792916LL, 263394727LL },
    { 16544750LL, 33089500LL, 16544750LL, -254072971LL, 51816515LL },
    { 16544750LL, 33089500LL, 16544750LL, -254072971LL, 51816515LL },
    { 277184477LL, -522237490LL, 246097559LL, -522653760LL, 254430310LL },
    { 270593686LL, -532884685LL, 262390006LL, -532884685LL, 264548236LL },
    { 266881367LL, -529570422LL, 263427231LL, -529570422LL, 261873142LL },
    { 260976940LL, -502126179LL, 244549970LL, -502126179LL, 237091454LL },
    { 269543873LL, -519419146LL, 259238038LL, -519419146LL, 260346455LL },
    { 255734472LL, -479834048LL, 241092716LL, -479834048LL, 228391731LL },
    { 205844286LL, -259307484LL, 121005644LL, -259307484LL, 58414475LL },
};

static const struct ntasi_dsp_bq_coeffs ntasi_dsp_j316_tweeter[10] = {
    { 255517717LL, -511035434LL, 255517717LL, -478213449LL, 214359370LL },
    { 251348667LL, -429679812LL, 215063414LL, -462546094LL, 230842906LL },
    { 266375998LL, -490542178LL, 229078442LL, -490542178LL, 227018984LL },
    { 265728104LL, -507469748LL, 254802666LL, -507469748LL, 252095315LL },
    { 264345302LL, -481242501LL, 248940796LL, -481242501LL, 244850641LL },
    { 266336376LL, -437404447LL, 249228628LL, -437404447LL, 247129548LL },
    { 284267330LL, -166139187LL, 183858150LL, -166139187LL, 199690024LL },
    { 267490944LL, -412385872LL, 233858454LL, -412385872LL, 232913942LL },
    { 237502775LL, 158093564LL, 117916665LL, 158093564LL, 86983984LL },
    { 285111534LL, 366936316LL, 185506949LL, 366936316LL, 202183027LL },
};

/* J415 / J615 / J715 (15" MacBook Air) calibrated cascades. */
static const struct ntasi_dsp_bq_coeffs ntasi_dsp_j415_woofer[12] = {
    { 151102783LL, -302205566LL, 151102783LL, -531998768LL, 263611757LL },
    { 14295261LL, 28590522LL, 14295261LL, -281146606LL, 69892192LL },
    { 11131120LL, 22262240LL, 11131120LL, -352754230LL, 128843255LL },
    { 14659688LL, 29319376LL, 14659688LL, -383876126LL, 174079423LL },
    { 16262968LL, 32525936LL, 16262968LL, -411711902LL, 208328319LL },
    { 271432413LL, -526792313LL, 255666461LL, -526885577LL, 258570153LL },
    { 270241261LL, -531323829LL, 261245906LL, -531323829LL, 263051711LL },
    { 266163351LL, -501459088LL, 253103927LL, -501459088LL, 250831822LL },
    { 269661532LL, -528047066LL, 261807603LL, -528047066LL, 263033679LL },
    { 265044339LL, -514488175LL, 258748533LL, -514488175LL, 255357416LL },
    { 231258652LL, -224834317LL, 67786856LL, -224834317LL, 30610052LL },
    { 263295605LL, -481495648LL, 254304204LL, -481495648LL, 249164353LL },
};

static const struct ntasi_dsp_bq_coeffs ntasi_dsp_j415_tweeter[10] = {
    { 71022755LL, -142045510LL, 71022755LL, -223456508LL, 70470931LL },
    { 205302671LL, -410605342LL, 205302671LL, -337488479LL, 215286749LL },
    { 228055939LL, -456111878LL, 228055939LL, -405684646LL, 238103652LL },
    { 445996825LL, -17403696LL, 75657304LL, 170803188LL, 65011788LL },
    { 296038475LL, -444806942LL, 193640096LL, -444806942LL, 221243115LL },
    { 279221673LL, 488598737LL, 249633789LL, 488598737LL, 260420005LL },
    { 233960045LL, -143340219LL, 167980501LL, -143340219LL, 133505090LL },
    { 338227051LL, -97927430LL, 109508943LL, -97927430LL, 179300538LL },
    { 265912138LL, 311699506LL, 180749528LL, 311699506LL, 178226210LL },
    { 334138719LL, 262439300LL, 37064844LL, 262439300LL, 102768106LL },
};

static const struct ntasi_dsp_profile_cfg ntasi_dsp_profiles[4] = {
    /* NTASI_MCA_DSP_PROFILE_GENERIC_LR4 */
    {
        false,
        { { 0 }, { 0 }, { 0 }, { 0 }, 0, 0, 0, 0 },
        4u, ntasi_dsp_generic_woofer,
        2u, ntasi_dsp_generic_tweeter,
        false,
        { 0 }, { 0 },
        NULL, NULL, NULL
    },
    /* NTASI_MCA_DSP_PROFILE_J314 (14" MacBook Pro) */
    {
        true,
        {
            { 267938988LL, -535877976LL, 267938988LL, -535877057LL, 267443437LL },
            { 45157LL, 90314LL, 45157LL, -526933455LL, 258678628LL },
            { 263511885LL, -527023770LL, 263511885LL, -526933455LL, 258678628LL },
            { 392001LL, 784002LL, 392001LL, -507083456LL, 240216003LL },
            362387866LL,
            603979776LL,
            125385588LL,
            254570739LL
        },
        12u, ntasi_dsp_j314_woofer,
        10u, ntasi_dsp_j314_tweeter,
        true,
        { 160372LL, 320744LL, 160372LL, -517995036LL, 250201067LL },
        { 259157890LL, -518315780LL, 259157890LL, -517995036LL, 250201067LL },
        ntasi_dsp_bp_lut_j314,
        ntasi_dsp_lim_lut_woofer,
        ntasi_dsp_lim_lut_tweeter
    },
    /* NTASI_MCA_DSP_PROFILE_J316 (16" MacBook Pro) */
    {
        true,
        {
            { 267938988LL, -535877976LL, 267938988LL, -535877057LL, 267443437LL },
            { 17761LL, 35522LL, 17761LL, -530659584LL, 262295173LL },
            { 265347553LL, -530695106LL, 265347553LL, -530659584LL, 262295173LL },
            { 156250LL, 312500LL, 156250LL, -518243217LL, 250432760LL },
            281857229LL,
            496605594LL,
            0LL,
            432364096LL
        },
        12u, ntasi_dsp_j316_woofer,
        10u, ntasi_dsp_j316_tweeter,
        true,
        { 70237LL, 140474LL, 70237LL, -524449853LL, 256295344LL },
        { 262295163LL, -524590326LL, 262295163LL, -524449853LL, 256295344LL },
        ntasi_dsp_bp_lut_j316,
        ntasi_dsp_lim_lut_woofer,
        ntasi_dsp_lim_lut_tweeter
    },
    /* NTASI_MCA_DSP_PROFILE_J415 (15" MacBook Air) */
    {
        true,
        {
            { 267938988LL, -535877976LL, 267938988LL, -535877057LL, 267443437LL },
            { 45157LL, 90314LL, 45157LL, -526933455LL, 258678628LL },
            { 263511885LL, -527023770LL, 263511885LL, -526933455LL, 258678628LL },
            { 392001LL, 784002LL, 392001LL, -507083456LL, 240216003LL },
            469762048LL,
            496605594LL,
            0LL,
            432364096LL
        },
        12u, ntasi_dsp_j415_woofer,
        10u, ntasi_dsp_j415_tweeter,
        true,
        { 45157LL, 90314LL, 45157LL, -526933455LL, 258678628LL },
        { 263511885LL, -527023770LL, 263511885LL, -526933455LL, 258678628LL },
        ntasi_dsp_bp_lut_j314,
        ntasi_dsp_lim_lut_woofer,
        ntasi_dsp_lim_lut_tweeter
    },
};

/* ---- integer fixed-point primitives ----------------------------------- */

static int64_t dsp_abs_i64(int64_t v)
{
    return (v < 0) ? -v : v;
}

static int64_t dsp_div_q28(int64_t acc)
{
    if (acc >= 0) {
        return (acc + NTASI_DSP_Q28_HALF) >> NTASI_DSP_Q28_SHIFT;
    }
    return -((-acc + NTASI_DSP_Q28_HALF) >> NTASI_DSP_Q28_SHIFT);
}

static int64_t dsp_mul_q28(int64_t x, int64_t c_q28)
{
    return dsp_div_q28(x * c_q28);
}

static int64_t dsp_s32_to_q26(int32_t s)
{
    int64_t v = (int64_t)s;

    return (v >= 0) ? (v >> 5) : -((-v) >> 5);
}

static int32_t dsp_q26_to_s32(int64_t v)
{
    int64_t scaled;

    if (v >= NTASI_DSP_UNITY) {
        return INT32_MAX;
    }
    if (v <= -NTASI_DSP_UNITY) {
        return INT32_MIN;
    }
    scaled = v * 32LL;
    if (scaled > (int64_t)INT32_MAX) {
        return INT32_MAX;
    }
    if (scaled < (int64_t)INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)scaled;
}

/* Direct Form I biquad with 1st-order symmetric quantization error feedback.
 * Eliminates low-frequency limit cycles and pushes 20 Hz quantization noise
 * below -130 dBFS using pure 64-bit integer multiplies. */
static int64_t dsp_bq_step(struct ntasi_mca_dsp_bq_state *s,
                           const struct ntasi_dsp_bq_coeffs *c,
                           int64_t x)
{
    int64_t acc = c->b0 * x + c->b1 * s->x1 + c->b2 * s->x2 -
                  c->a1 * s->y1 - c->a2 * s->y2 + s->err;
    int64_t y = dsp_div_q28(acc);

    s->err = acc - y * NTASI_DSP_Q28_ONE;
    s->x2 = s->x1;
    s->x1 = x;
    s->y2 = s->y1;
    s->y1 = y;
    return y;
}

static int64_t dsp_bq_cascade(struct ntasi_mca_dsp_bq_state *states,
                              const struct ntasi_dsp_bq_coeffs *coeffs,
                              size_t count, int64_t x)
{
    size_t k;

    for (k = 0; k < count; k++) {
        x = dsp_bq_step(&states[k], &coeffs[k], x);
    }
    return x;
}

/* Fixed-point tanh(x) for Q37.26 input/output, max error < 3e-5 (-90 dB). */
static int64_t dsp_tanh_q26(int64_t x)
{
    int64_t ax = dsp_abs_i64(x);
    int64_t y;

    if (ax >= NTASI_DSP_TANH_MAX_X) {
        y = NTASI_DSP_UNITY;
    } else {
        size_t idx = (size_t)(ax >> NTASI_DSP_TANH_STEP_SH);
        int64_t frac = ax & NTASI_DSP_TANH_FRAC_MK;
        int64_t t0 = (int64_t)ntasi_dsp_tanh_lut[idx];
        int64_t t1 = (int64_t)ntasi_dsp_tanh_lut[idx + 1u];
        int64_t val_q28 = t0 + (((t1 - t0) * frac) >> NTASI_DSP_TANH_STEP_SH);

        y = (val_q28 + 2LL) >> 2;
    }
    return (x < 0) ? -y : y;
}

/* Smooth soft-clipper: bit-transparent below 0.94 (-0.54 dBFS), smooth tanh
 * transition into +-1.0 above 0.94.  Strictly bounded to [-UNITY, +UNITY]. */
static int64_t dsp_soft_clip_q26(int64_t x)
{
    int64_t ax = dsp_abs_i64(x);
    int64_t excess;
    int64_t u;
    int64_t y;

    if (ax <= NTASI_DSP_SC_THRESH) {
        return x;
    }
    excess = ax - NTASI_DSP_SC_THRESH;
    if (excess >= 4LL * NTASI_DSP_SC_HEADROOM) {
        y = NTASI_DSP_UNITY;
    } else {
        u = (excess * 50LL) / 3LL; /* excess / 0.06 in Q37.26 */
        y = NTASI_DSP_SC_THRESH +
            ((NTASI_DSP_SC_HEADROOM * dsp_tanh_q26(u) + (NTASI_DSP_UNITY >> 1)) >>
             NTASI_DSP_SIG_SHIFT);
        if (y > NTASI_DSP_UNITY) {
            y = NTASI_DSP_UNITY;
        }
    }
    return (x < 0) ? -y : y;
}

/* Stereo-linked peak envelope follower (pure integer, monotonic decay to 0). */
static int64_t dsp_env_step(int64_t env, int64_t l, int64_t r,
                            int64_t alpha_att, int64_t alpha_rel)
{
    int64_t al = dsp_abs_i64(l);
    int64_t ar = dsp_abs_i64(r);
    int64_t pk = (al > ar) ? al : ar;

    if (pk > env) {
        int64_t delta = dsp_div_q28((pk - env) * alpha_att);
        env += (delta > 0) ? delta : 1LL;
        if (env > pk) {
            env = pk;
        }
    } else if (env > pk) {
        int64_t delta = dsp_div_q28((env - pk) * alpha_rel);
        env -= (delta > 0) ? delta : 1LL;
        if (env < pk) {
            env = pk;
        }
    }
    return env;
}

/* Monotonic soft-knee compressor/limiter gain lookup (Q2.28). */
static int64_t dsp_comp_gain_q28(int64_t env, const int32_t lut[65])
{
    int64_t delta;
    size_t idx;
    int64_t frac;
    int64_t g0;
    int64_t g1;

    if (env <= NTASI_DSP_LUT_MIN_E) {
        return NTASI_DSP_Q28_ONE;
    }
    delta = env - NTASI_DSP_LUT_MIN_E;
    if (delta >= NTASI_DSP_LUT_SPAN_E) {
        int64_t tail = ((int64_t)lut[64] * NTASI_DSP_LUT_MAX_E) / env;
        return (tail > 0) ? tail : 1LL;
    }
    idx = (size_t)(delta >> NTASI_DSP_LUT_STEP_SH);
    frac = delta & NTASI_DSP_LUT_FRAC_MK;
    g0 = (int64_t)lut[idx];
    g1 = (int64_t)lut[idx + 1u];
    return g0 - (((g0 - g1) * frac) >> NTASI_DSP_LUT_STEP_SH);
}

/* Fixed-point port of chadmed/bankstown psychoacoustic bass enhancement. */
static int64_t dsp_bankstown_step(struct ntasi_mca_dsp_channel *ch,
                                  const struct ntasi_dsp_bankstown_cfg *cfg,
                                  int64_t x)
{
    int64_t bp;
    int64_t sat;
    int64_t harm;

    /* Band-pass input to [floor, ceil] so only bass fundamentals saturate. */
    bp = dsp_bq_step(&ch->bass_hp_floor, &cfg->hp_floor, x);
    bp = dsp_bq_step(&ch->bass_lp_ceil, &cfg->lp_ceil, bp);

    /* Odd (3rd) harmonic from symmetric tanh saturation. */
    sat = dsp_mul_q28(dsp_tanh_q26(dsp_mul_q28(bp, cfg->sat_third)),
                      cfg->scale_third);
    /* Even (2nd) harmonic from half-wave asymmetric tanh saturation. */
    if (bp <= 0 && cfg->scale_second != 0) {
        sat += dsp_mul_q28(dsp_tanh_q26(dsp_mul_q28(bp, cfg->sat_second)),
                           cfg->scale_second);
    }

    /* Band-pass synthesized harmonics to [final_hp, 3 * ceil] and sum back. */
    harm = dsp_bq_step(&ch->bass_hp_final, &cfg->hp_final, sat);
    harm = dsp_bq_step(&ch->bass_lp_clamp, &cfg->lp_clamp, harm);
    return x + harm;
}

/* ---- board profile dispatch & lifecycle ------------------------------- */

static bool dsp_board_prefix(const char *board, const char *prefix)
{
    size_t i;

    for (i = 0; prefix[i] != '\0'; i++) {
        char c = board[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != prefix[i]) {
            return false;
        }
    }
    return true;
}

enum ntasi_mca_dsp_profile ntasi_mca_dsp_profile_for_board(const char *board)
{
    if (board == NULL || board[0] == '\0') {
        return NTASI_MCA_DSP_PROFILE_GENERIC_LR4;
    }

    /* 14" MacBook Pro family (M1 Pro/Max, M2 Pro/Max, M3/Pro/Max).
     * M4 MBPs (j604/j614) have uncalibrated enclosures and swapped Woofer-2/
     * Tweeter TDM slots and intentionally fall back to GENERIC_LR4. */
    if (dsp_board_prefix(board, "j314") || dsp_board_prefix(board, "j414") ||
        dsp_board_prefix(board, "j504") || dsp_board_prefix(board, "j514")) {
        return NTASI_MCA_DSP_PROFILE_J314;
    }

    /* 16" MacBook Pro family (M1 Pro/Max, M2 Pro/Max, M3 Pro/Max).
     * M4 MBPs (j616) intentionally fall back to GENERIC_LR4. */
    if (dsp_board_prefix(board, "j316") || dsp_board_prefix(board, "j416") ||
        dsp_board_prefix(board, "j516")) {
        return NTASI_MCA_DSP_PROFILE_J316;
    }

    /* 15" MacBook Air family (M2, M3, M4). */
    if (dsp_board_prefix(board, "j415") || dsp_board_prefix(board, "j615") ||
        dsp_board_prefix(board, "j715")) {
        return NTASI_MCA_DSP_PROFILE_J415;
    }

    return NTASI_MCA_DSP_PROFILE_GENERIC_LR4;
}

const char *ntasi_mca_dsp_profile_name(enum ntasi_mca_dsp_profile profile)
{
    switch (profile) {
    case NTASI_MCA_DSP_PROFILE_J314: return "j314-14mbp";
    case NTASI_MCA_DSP_PROFILE_J316: return "j316-16mbp";
    case NTASI_MCA_DSP_PROFILE_J415: return "j415-15mba";
    case NTASI_MCA_DSP_PROFILE_GENERIC_LR4:
    default:
        return "generic-lr4";
    }
}

static void dsp_bq_clear(struct ntasi_mca_dsp_bq_state *s)
{
    s->x1 = 0;
    s->x2 = 0;
    s->y1 = 0;
    s->y2 = 0;
    s->err = 0;
}

void ntasi_mca_dsp_reset(struct ntasi_mca_dsp_state *st)
{
    size_t c;
    size_t k;

    if (st == NULL) {
        return;
    }
    for (c = 0; c < 2u; c++) {
        dsp_bq_clear(&st->ch[c].bass_hp_floor);
        dsp_bq_clear(&st->ch[c].bass_lp_ceil);
        dsp_bq_clear(&st->ch[c].bass_hp_final);
        dsp_bq_clear(&st->ch[c].bass_lp_clamp);
        for (k = 0; k < NTASI_MCA_DSP_MAX_WOOFER_STAGES; k++) {
            dsp_bq_clear(&st->ch[c].woofer[k]);
        }
        for (k = 0; k < NTASI_MCA_DSP_MAX_TWEETER_STAGES; k++) {
            dsp_bq_clear(&st->ch[c].tweeter[k]);
        }
        for (k = 0; k < 2u; k++) {
            dsp_bq_clear(&st->ch[c].bp_lp[k]);
            dsp_bq_clear(&st->ch[c].bp_hp[k]);
        }
    }
    st->env_woofer_bp = 0;
    st->env_woofer_lim = 0;
    st->env_tweeter_lim = 0;
}

void ntasi_mca_dsp_init(struct ntasi_mca_dsp_state *st,
                        enum ntasi_mca_dsp_profile profile)
{
    if (st == NULL) {
        return;
    }
    switch (profile) {
    case NTASI_MCA_DSP_PROFILE_J314:
    case NTASI_MCA_DSP_PROFILE_J316:
    case NTASI_MCA_DSP_PROFILE_J415:
        st->profile = profile;
        break;
    case NTASI_MCA_DSP_PROFILE_GENERIC_LR4:
    default:
        st->profile = NTASI_MCA_DSP_PROFILE_GENERIC_LR4;
        break;
    }
    /* Default M1-M3 / 15" MBA 6-amp TDM slot layout: LW1, RW1, LT, RT, LW2, RW2. */
    st->slot_count = (uint8_t)NTASI_SPKSAFE_SPEAKER_COUNT;
    st->slot_role[NTASI_SPKSAFE_LEFT_WOOFER_1]  = (uint8_t)NTASI_MCA_DSP_SLOT_LEFT_WOOFER;
    st->slot_role[NTASI_SPKSAFE_RIGHT_WOOFER_1] = (uint8_t)NTASI_MCA_DSP_SLOT_RIGHT_WOOFER;
    st->slot_role[NTASI_SPKSAFE_LEFT_TWEETER]   = (uint8_t)NTASI_MCA_DSP_SLOT_LEFT_TWEETER;
    st->slot_role[NTASI_SPKSAFE_RIGHT_TWEETER]  = (uint8_t)NTASI_MCA_DSP_SLOT_RIGHT_TWEETER;
    st->slot_role[NTASI_SPKSAFE_LEFT_WOOFER_2]  = (uint8_t)NTASI_MCA_DSP_SLOT_LEFT_WOOFER;
    st->slot_role[NTASI_SPKSAFE_RIGHT_WOOFER_2] = (uint8_t)NTASI_MCA_DSP_SLOT_RIGHT_WOOFER;
    ntasi_mca_dsp_reset(st);
}

bool ntasi_mca_dsp_configure_slots_n(struct ntasi_mca_dsp_state *st,
                                     const struct ntasi_tas2764_amp_desc *amps,
                                     size_t amp_count)
{
    uint8_t roles[NTASI_SPKSAFE_SPEAKER_COUNT];
    uint32_t seen_mask = 0u;
    uint32_t expected_mask;
    size_t i;

    if (st == NULL || amps == NULL || amp_count == 0u ||
        amp_count > NTASI_SPKSAFE_SPEAKER_COUNT) {
        return false;
    }
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        roles[i] = 0xFFu;
    }
    for (i = 0; i < amp_count; i++) {
        uint8_t slot = amps[i].tdm_slot;
        bool is_right;
        bool is_tweeter;

        if (slot >= amp_count) {
            return false;
        }
        if ((seen_mask & (1u << slot)) != 0u) {
            return false;
        }
        seen_mask |= (1u << slot);
        is_right = ((slot & 1u) != 0u);
        is_tweeter = (amps[i].kind == NTASI_TAS2764_TWEETER);
        if (amp_count == 1u && !is_tweeter) {
            roles[slot] = (uint8_t)NTASI_MCA_DSP_SLOT_MONO_WOOFER;
        } else {
            roles[slot] = (uint8_t)(is_tweeter
                                        ? (is_right ? NTASI_MCA_DSP_SLOT_RIGHT_TWEETER
                                                    : NTASI_MCA_DSP_SLOT_LEFT_TWEETER)
                                        : (is_right ? NTASI_MCA_DSP_SLOT_RIGHT_WOOFER
                                                    : NTASI_MCA_DSP_SLOT_LEFT_WOOFER));
        }
    }
    expected_mask = (1u << amp_count) - 1u;
    if (seen_mask != expected_mask) {
        return false;
    }
    st->slot_count = (uint8_t)amp_count;
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        st->slot_role[i] = roles[i];
    }
    return true;
}

bool ntasi_mca_dsp_configure_slots(struct ntasi_mca_dsp_state *st,
                                   const struct ntasi_tas2764_amp_desc *amps,
                                   size_t amp_count)
{
    if (amp_count != NTASI_SPKSAFE_SPEAKER_COUNT) {
        return false;
    }
    return ntasi_mca_dsp_configure_slots_n(st, amps, amp_count);
}

/* ---- main multi-amp stereo render processor --------------------------- */

int ntasi_mca_dsp_process(struct ntasi_mca_dsp_state *st,
                          const int32_t *in, size_t frames,
                          int32_t *out, size_t out_capacity)
{
    const struct ntasi_dsp_profile_cfg *cfg;
    size_t ch_count;
    size_t f;

    if (st == NULL || in == NULL || out == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    ch_count = st->slot_count;
    if (ch_count == 0u || ch_count > NTASI_SPKSAFE_SPEAKER_COUNT) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (frames > (size_t)-1 / ch_count) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (out_capacity < frames * ch_count) {
        return NTASI_MCA_RENDER_ERR_CAPACITY;
    }

    switch (st->profile) {
    case NTASI_MCA_DSP_PROFILE_J314:
    case NTASI_MCA_DSP_PROFILE_J316:
    case NTASI_MCA_DSP_PROFILE_J415:
        cfg = &ntasi_dsp_profiles[(size_t)st->profile];
        break;
    case NTASI_MCA_DSP_PROFILE_GENERIC_LR4:
    default:
        cfg = &ntasi_dsp_profiles[0];
        break;
    }

    for (f = 0; f < frames; f++) {
        int64_t xl = dsp_s32_to_q26(in[f * 2u + 0u]);
        int64_t xr = dsp_s32_to_q26(in[f * 2u + 1u]);
        int64_t wl;
        int64_t wr;
        int64_t tl;
        int64_t tr;
        int32_t wl32;
        int32_t wr32;
        int32_t tl32;
        int32_t tr32;
        int32_t wm32;
        size_t base = f * ch_count;

        /* Stage 1: Psychoacoustic bass enhancement (Bankstown). */
        if (cfg->has_bankstown) {
            xl = dsp_bankstown_step(&st->ch[0], &cfg->bankstown, xl);
            xr = dsp_bankstown_step(&st->ch[1], &cfg->bankstown, xr);
        }

        /* Stage 2: Calibrated per-way acoustic voicing + crossover. */
        wl = dsp_bq_cascade(st->ch[0].woofer, cfg->woofer, cfg->woofer_stages, xl);
        wr = dsp_bq_cascade(st->ch[1].woofer, cfg->woofer, cfg->woofer_stages, xr);
        tl = dsp_bq_cascade(st->ch[0].tweeter, cfg->tweeter, cfg->tweeter_stages, xl);
        tr = dsp_bq_cascade(st->ch[1].tweeter, cfg->tweeter, cfg->tweeter_stages, xr);

        /* Stage 3: Multiband woofer bass compression + broadband limiters. */
        if (cfg->has_dynamics) {
            int64_t lo_l;
            int64_t lo_r;
            int64_t hi_l;
            int64_t hi_r;
            int64_t g_bp;
            int64_t g_wl;
            int64_t g_tl;

            /* 2-band LR4 split for low-frequency woofer excursion/headroom control. */
            lo_l = dsp_bq_step(&st->ch[0].bp_lp[0], &cfg->bp_lp, wl);
            lo_l = dsp_bq_step(&st->ch[0].bp_lp[1], &cfg->bp_lp, lo_l);
            hi_l = dsp_bq_step(&st->ch[0].bp_hp[0], &cfg->bp_hp, wl);
            hi_l = dsp_bq_step(&st->ch[0].bp_hp[1], &cfg->bp_hp, hi_l);

            lo_r = dsp_bq_step(&st->ch[1].bp_lp[0], &cfg->bp_lp, wr);
            lo_r = dsp_bq_step(&st->ch[1].bp_lp[1], &cfg->bp_lp, lo_r);
            hi_r = dsp_bq_step(&st->ch[1].bp_hp[0], &cfg->bp_hp, wr);
            hi_r = dsp_bq_step(&st->ch[1].bp_hp[1], &cfg->bp_hp, hi_r);

            st->env_woofer_bp = dsp_env_step(st->env_woofer_bp, lo_l, lo_r,
                                             NTASI_DSP_ALPHA_ATT_1MS,
                                             NTASI_DSP_ALPHA_REL_100MS);
            g_bp = dsp_comp_gain_q28(st->env_woofer_bp, cfg->bp_lut);
            wl = dsp_mul_q28(lo_l, g_bp) + hi_l;
            wr = dsp_mul_q28(lo_r, g_bp) + hi_r;

            /* Broadband stereo-linked woofer safety limiter + soft-clipper. */
            st->env_woofer_lim = dsp_env_step(st->env_woofer_lim, wl, wr,
                                              NTASI_DSP_ALPHA_ATT_025MS,
                                              NTASI_DSP_ALPHA_REL_100MS);
            g_wl = dsp_comp_gain_q28(st->env_woofer_lim, cfg->w_lim_lut);
            wl = dsp_soft_clip_q26(dsp_mul_q28(wl, g_wl));
            wr = dsp_soft_clip_q26(dsp_mul_q28(wr, g_wl));

            /* Broadband stereo-linked tweeter safety limiter + soft-clipper. */
            st->env_tweeter_lim = dsp_env_step(st->env_tweeter_lim, tl, tr,
                                               NTASI_DSP_ALPHA_ATT_025MS,
                                               NTASI_DSP_ALPHA_REL_60MS);
            g_tl = dsp_comp_gain_q28(st->env_tweeter_lim, cfg->t_lim_lut);
            tl = dsp_soft_clip_q26(dsp_mul_q28(tl, g_tl));
            tr = dsp_soft_clip_q26(dsp_mul_q28(tr, g_tl));
        }

        wl32 = dsp_q26_to_s32(wl);
        wr32 = dsp_q26_to_s32(wr);
        tl32 = dsp_q26_to_s32(tl);
        tr32 = dsp_q26_to_s32(tr);
        wm32 = dsp_q26_to_s32((wl >> 1) + (wr >> 1));

        {
            int32_t ways[5];
            size_t slot;

            ways[NTASI_MCA_DSP_SLOT_LEFT_WOOFER]  = wl32;
            ways[NTASI_MCA_DSP_SLOT_RIGHT_WOOFER] = wr32;
            ways[NTASI_MCA_DSP_SLOT_LEFT_TWEETER] = tl32;
            ways[NTASI_MCA_DSP_SLOT_RIGHT_TWEETER] = tr32;
            ways[NTASI_MCA_DSP_SLOT_MONO_WOOFER]  = wm32;

            for (slot = 0; slot < ch_count; slot++) {
                uint8_t role = st->slot_role[slot];
                out[base + slot] = (role < 5u) ? ways[role] : 0;
            }
        }
    }
    return NTASI_MCA_RENDER_OK;
}

int ntasi_mca_dsp_process_6amp(struct ntasi_mca_dsp_state *st,
                               const int32_t *in, size_t frames,
                               int32_t *out, size_t out_capacity)
{
    if (st == NULL || in == NULL || out == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    if (st->slot_count != NTASI_SPKSAFE_SPEAKER_COUNT) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    return ntasi_mca_dsp_process(st, in, frames, out, out_capacity);
}
