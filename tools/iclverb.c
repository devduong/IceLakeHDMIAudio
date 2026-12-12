#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOReturn.h>
#include <ctype.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *label;
    uint32_t nid;
    uint32_t verb;
    uint32_t param;
} VerbSpec;

typedef struct {
    int32_t ret;
    uint32_t resp;
} VerbResult;

static int run_verb_batch(const VerbSpec *specs, size_t count, VerbResult *out) {
    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("IceLakeHDMIAudio"));
    if (svc == MACH_PORT_NULL) {
        fprintf(stderr,
                "Error: IceLakeHDMIAudio IOService not found (is v1.0.4+ loaded and registered?)\n");
        return 1;
    }

    CFMutableArrayRef reqArr = CFArrayCreateMutable(
        kCFAllocatorDefault, (CFIndex)count, &kCFTypeArrayCallBacks);
    if (!reqArr) {
        IOObjectRelease(svc);
        fprintf(stderr, "Error: CFArrayCreateMutable failed\n");
        return 1;
    }

    for (size_t i = 0; i < count; ++i) {
        int64_t packed = ((int64_t)(specs[i].nid & 0xffU) << 32) |
                         ((int64_t)(specs[i].verb & 0xffffU) << 16) |
                         ((int64_t)(specs[i].param & 0xffffU));
        CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &packed);
        if (!num) {
            CFRelease(reqArr);
            IOObjectRelease(svc);
            fprintf(stderr, "Error: CFNumberCreate failed\n");
            return 1;
        }
        CFArrayAppendValue(reqArr, num);
        CFRelease(num);
    }

    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!dict) {
        CFRelease(reqArr);
        IOObjectRelease(svc);
        fprintf(stderr, "Error: CFDictionaryCreateMutable failed\n");
        return 1;
    }
    CFDictionarySetValue(dict, CFSTR("ICLVerbs"), reqArr);
    CFRelease(reqArr);

    kern_return_t kr = IORegistryEntrySetCFProperties(svc, dict);
    CFRelease(dict);
    if (kr != KERN_SUCCESS) {
        if (kr == kIOReturnNotPrivileged) {
            fprintf(stderr,
                    "Error: IORegistryEntrySetCFProperties returned kIOReturnNotPrivileged (0x%08x). Try running with sudo.\n",
                    kr);
        } else {
            fprintf(stderr,
                    "Error: IORegistryEntrySetCFProperties failed: 0x%08x\n",
                    kr);
        }
        IOObjectRelease(svc);
        return 1;
    }

    CFTypeRef prop = IORegistryEntryCreateCFProperty(
        svc, CFSTR("ICLVerbResults"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);

    if (!prop || CFGetTypeID(prop) != CFArrayGetTypeID()) {
        if (prop) {
            CFRelease(prop);
        }
        fprintf(stderr, "Error: missing or invalid ICLVerbResults property\n");
        return 1;
    }

    CFArrayRef resArr = (CFArrayRef)prop;
    CFIndex resCount = CFArrayGetCount(resArr);
    if ((size_t)resCount < count) {
        CFRelease(prop);
        fprintf(stderr, "Error: expected %zu results, got %ld\n", count, (long)resCount);
        return 1;
    }

    for (size_t i = 0; i < count; ++i) {
        CFTypeRef item = CFArrayGetValueAtIndex(resArr, (CFIndex)i);
        int64_t val = 0;
        if (item && CFGetTypeID(item) == CFNumberGetTypeID() &&
            CFNumberGetValue((CFNumberRef)item, kCFNumberSInt64Type, &val)) {
            uint64_t u = (uint64_t)val;
            out[i].ret = (int32_t)(uint32_t)(u >> 32);
            out[i].resp = (uint32_t)(u & 0xffffffffU);
        } else {
            out[i].ret = kIOReturnError;
            out[i].resp = 0;
        }
    }

    CFRelease(prop);
    return 0;
}

static int parse_u32(const char *s, uint32_t *out) {
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if (!s[0] || !end || *end != '\0' || v > 0xffffffffUL) {
        return 1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int cmd_single(const char *nid_s, const char *verb_s, const char *param_s) {
    VerbSpec spec;
    spec.label = "single";
    if (parse_u32(nid_s, &spec.nid) || parse_u32(verb_s, &spec.verb) || parse_u32(param_s, &spec.param)) {
        fprintf(stderr, "Error: invalid numeric argument\n");
        return 2;
    }
    VerbResult res;
    if (run_verb_batch(&spec, 1, &res) != 0) {
        return 1;
    }
    printf("0x%02x 0x%03x 0x%04x -> ret=0x%08x resp=0x%08x\n",
           spec.nid, spec.verb, spec.param, (uint32_t)res.ret, res.resp);
    return 0;
}

static int cmd_dump(void) {
    VerbSpec specs[160];
    size_t n = 0;

    specs[n++] = (VerbSpec){ "sanity_vendor_id", 0x00, 0xF00, 0x00 };
    specs[n++] = (VerbSpec){ "sanity_vendor_f81", 0x02, 0xF81, 0x00 };
    specs[n++] = (VerbSpec){ "sanity_afg_subnodes", 0x01, 0xF00, 0x04 };
    specs[n++] = (VerbSpec){ "sanity_afg_power", 0x01, 0xF05, 0x00 };

    for (uint32_t nid = 2; nid <= 0x0b; ++nid) {
        static char cap_labels[10][24];
        snprintf(cap_labels[nid - 2], sizeof(cap_labels[nid - 2]), "nid_%02x_wcaps", nid);
        specs[n++] = (VerbSpec){ cap_labels[nid - 2], nid, 0xF00, 0x09 };
    }

    static const uint32_t convs[4] = { 3, 5, 7, 9 };
    static char conv_labels[4][6][32];
    for (size_t i = 0; i < 4; ++i) {
        uint32_t c = convs[i];
        snprintf(conv_labels[i][0], 32, "conv_%u_stream_ch", c);
        specs[n++] = (VerbSpec){ conv_labels[i][0], c, 0xF06, 0x00 };
        snprintf(conv_labels[i][1], 32, "conv_%u_fmt_a00", c);
        specs[n++] = (VerbSpec){ conv_labels[i][1], c, 0xA00, 0x00 };
        snprintf(conv_labels[i][2], 32, "conv_%u_fmt_a", c);
        specs[n++] = (VerbSpec){ conv_labels[i][2], c, 0x00A, 0x00 };
        snprintf(conv_labels[i][3], 32, "conv_%u_dig_conv", c);
        specs[n++] = (VerbSpec){ conv_labels[i][3], c, 0xF0D, 0x00 };
        snprintf(conv_labels[i][4], 32, "conv_%u_power", c);
        specs[n++] = (VerbSpec){ conv_labels[i][4], c, 0xF05, 0x00 };
        snprintf(conv_labels[i][5], 32, "conv_%u_ch_count", c);
        specs[n++] = (VerbSpec){ conv_labels[i][5], c, 0xF2D, 0x00 };
    }

    static const uint32_t pins[5] = { 4, 6, 8, 10, 11 };
    static char pin_labels[5][12][32];
    for (size_t i = 0; i < 5; ++i) {
        uint32_t p = pins[i];
        snprintf(pin_labels[i][0], 32, "pin_%u_cfg_default", p);
        specs[n++] = (VerbSpec){ pin_labels[i][0], p, 0xF1C, 0x00 };
        snprintf(pin_labels[i][1], 32, "pin_%u_pin_ctl", p);
        specs[n++] = (VerbSpec){ pin_labels[i][1], p, 0xF07, 0x00 };
        snprintf(pin_labels[i][2], 32, "pin_%u_conn_sel", p);
        specs[n++] = (VerbSpec){ pin_labels[i][2], p, 0xF01, 0x00 };
        snprintf(pin_labels[i][3], 32, "pin_%u_conn_len", p);
        specs[n++] = (VerbSpec){ pin_labels[i][3], p, 0xF00, 0x0E };
        snprintf(pin_labels[i][4], 32, "pin_%u_conn_list0", p);
        specs[n++] = (VerbSpec){ pin_labels[i][4], p, 0xF02, 0x00 };
        snprintf(pin_labels[i][5], 32, "pin_%u_pin_sense", p);
        specs[n++] = (VerbSpec){ pin_labels[i][5], p, 0xF09, 0x00 };
        snprintf(pin_labels[i][6], 32, "pin_%u_power", p);
        specs[n++] = (VerbSpec){ pin_labels[i][6], p, 0xF05, 0x00 };
        snprintf(pin_labels[i][7], 32, "pin_%u_dev_sel", p);
        specs[n++] = (VerbSpec){ pin_labels[i][7], p, 0xF35, 0x00 };
        snprintf(pin_labels[i][8], 32, "pin_%u_eld_0", p);
        specs[n++] = (VerbSpec){ pin_labels[i][8], p, 0xF2F, 0x00 };
        snprintf(pin_labels[i][9], 32, "pin_%u_amp_out_l", p);
        specs[n++] = (VerbSpec){ pin_labels[i][9], p, 0x00B, 0x8000 };
        snprintf(pin_labels[i][10], 32, "pin_%u_amp_out_r", p);
        specs[n++] = (VerbSpec){ pin_labels[i][10], p, 0x00B, 0xA000 };
        snprintf(pin_labels[i][11], 32, "pin_%u_dip_xmit", p);
        specs[n++] = (VerbSpec){ pin_labels[i][11], p, 0xF32, 0x00 };
    }

    VerbResult res[160];
    if (run_verb_batch(specs, n, res) != 0) {
        return 1;
    }

    printf("%-20s  %-4s  %-5s  %-6s  %-10s  %-10s\n",
           "label", "nid", "verb", "param", "ret", "resp");
    for (size_t i = 0; i < n; ++i) {
        printf("%-20s  0x%02x  0x%03x  0x%04x  0x%08x  0x%08x\n",
               specs[i].label,
               specs[i].nid,
               specs[i].verb,
               specs[i].param,
               (uint32_t)res[i].ret,
               res[i].resp);
    }
    return 0;
}

static int cmd_eld(const char *pin_s) {
    uint32_t pin = 0;
    if (parse_u32(pin_s, &pin) || pin > 0x0bU) {
        fprintf(stderr, "Error: invalid pin NID\n");
        return 2;
    }

    VerbSpec specs[64];
    VerbResult res[64];
    for (uint32_t i = 0; i < 64; ++i) {
        specs[i].label = "eld";
        specs[i].nid = pin;
        specs[i].verb = 0xF2F;
        specs[i].param = i;
    }
    if (run_verb_batch(specs, 64, res) != 0) {
        return 1;
    }

    printf("ELD dump for pin NID %u (0x%02x):\n", pin, pin);
    uint8_t eld_bytes[64];
    int any_valid = 0;
    for (uint32_t i = 0; i < 64; ++i) {
        uint32_t r = res[i].resp;
        int valid = (res[i].ret == kIOReturnSuccess) && ((r & 0x80000000U) != 0);
        uint8_t b = (uint8_t)(r & 0xffU);
        eld_bytes[i] = b;
        if (valid) {
            any_valid = 1;
        }
        if (i % 8 == 0) {
            printf("  %02u:", i);
        }
        printf(" %02x%c", b, valid ? '*' : '.');
        if (i % 8 == 7) {
            printf("\n");
        }
    }
    printf("Valid bit (bit31) seen: %s\n", any_valid ? "yes" : "no");
    printf("ASCII: ");
    for (uint32_t i = 0; i < 64; ++i) {
        unsigned char c = eld_bytes[i];
        putchar(isprint(c) ? c : '.');
    }
    putchar('\n');
    if (any_valid) {
        uint32_t mnl = eld_bytes[4] & 0x1fU;
        if (mnl > 0 && 20U + mnl <= 64U) {
            printf("Monitor name (%uB): %.*s\n", mnl, (int)mnl, (const char *)(eld_bytes + 20));
        }
    }
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s <nid> <verb> <param>\n"
            "  %s dump\n"
            "  %s eld <pin>\n",
            prog, prog, prog);
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "dump") == 0) {
        return cmd_dump();
    }
    if (argc == 3 && strcmp(argv[1], "eld") == 0) {
        return cmd_eld(argv[2]);
    }
    if (argc == 4) {
        return cmd_single(argv[1], argv[2], argv[3]);
    }
    usage(argv[0]);
    return 2;
}
