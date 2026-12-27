// SPDX-License-Identifier: GPL-3.0-or-later
// V19 compact SDR counter. Keep the engine's uniform, blend state and sampling.
// Only antialiased glyph coverage is blended. No panel, shadow or outline.
#import <IOKit/IOKitLib.h>
static const char SX_SET[] = "0123456789%-fpscuGPU";
enum { SX_FONT = 24, SX_HEIGHT = 36, SX_PAD = 4, SX_GAP = 16 };
static float sx_advance[sizeof(SX_SET)];

static int silvex_hud; // Silvex's program is the one in fps_hud_pipeline
static int silvex_hud_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("SILVEX_HUD"); on = !e || strcmp(e, "0") != 0; }
    return on;
}

static NSString *const SX_SOURCE = @
    "struct V { float4 position [[position]]; float2 uv; };\n"
    "struct Hud { float4 rect, inv_target, color; uint count0, fps_chars, count1, count2, count3, bar_on; float bar_frac, bar_w; uchar chars[128]; };\n"
    "vertex V sx_vertex(uint id [[vertex_id]], constant Hud &h [[buffer(0)]]) {\n"
    "    float2 k = float2(id == 1 || id == 3 || id == 4, id == 2 || id == 4 || id == 5);\n"
    "    float2 px = (h.rect.xy + k * h.rect.zw) * h.inv_target.w;\n"
    "    V o; o.position = float4(px.x * h.inv_target.x * 2 - 1, 1 - px.y * h.inv_target.y * 2, 0, 1); o.uv = k * h.rect.zw; return o;\n"
    "}\n"
    "static inline float sx_ink(uint glyph, int2 p) {\n"
    "    if (any(p < 0) || any(p >= kCell)) return 0.f;\n"
    "    uint at = (glyph * uint(kCell.y) + uint(p.y)) * uint(kCell.x) + uint(p.x);\n"
    "    uint v = kInk[at >> 3u] >> ((at & 7u) * 4u);\n"
    "    return float(v & 15u) / 15.0f;\n"
    "}\n"
    "fragment float4 sx_fragment(V v [[stage_in]], constant Hud &h [[buffer(0)]]) {\n"
    "    uint field = v.uv.x >= h.color.z - 4.f ? 2u : v.uv.x >= h.color.y - 4.f ? 1u : 0u;\n"
    "    uint count = field == 0u ? h.count0 : field == 1u ? h.count1 : h.count2;\n"
    "    float2 p = v.uv - float2(h.color[field],0);\n"
    "    float ink = 0.f;\n"
    "    for (uint i = 0u; i < count && p.x >= -4.f; i++) {\n"
    "        uint glyph = h.chars[field * 32u + i];\n"
    "        float width = kAdvance[glyph];\n"
    "        if (p.x < width + 4.f) {\n"
    "            float2 t = p + float2(4,0) - .5f;\n"
    "            int2 b = int2(floor(t));\n"
    "            float2 f = fract(t);\n"
    "            ink = max(ink, mix(mix(sx_ink(glyph,b),sx_ink(glyph,b+int2(1,0)),f.x),\n"
    "                               mix(sx_ink(glyph,b+int2(0,1)),sx_ink(glyph,b+int2(1,1)),f.x),f.y));\n"
    "        }\n"
    "        p.x -= width;\n"
    "    }\n"
    "    if (ink <= 0.f) discard_fragment();\n"
    "    float3 tone = field == 0u ? float3(.49f,1.f,.53f) :\n"
    "                  field == 1u ? float3(.36f,.87f,1.f) : float3(1.f,.73f,.33f);\n"
    "    return float4(tone,ink);\n"
    "}\n";

// One font, four bits of coverage per pixel. No extra textures or passes.
static NSString *sx_atlas(void)
{
    NSMutableString *advances = [NSMutableString string], *ink = [NSMutableString string];
    const size_t n = sizeof(SX_SET) - 1, h = SX_HEIGHT;
    size_t w = 0, total = 0;
    uint32_t word = 0;
    NSFont *font = [NSFont monospacedDigitSystemFontOfSize:SX_FONT weight:NSFontWeightSemibold];
    if (!font) return nil;
    NSDictionary *look = @{ NSFontAttributeName: font, NSForegroundColorAttributeName: NSColor.whiteColor };
    for (size_t g = 0; g < n; g++) {
        NSString *s = [NSString stringWithFormat:@"%c", SX_SET[g]];
        sx_advance[g] = ceilf((float)[s sizeWithAttributes:look].width);
        w = MAX(w, (size_t)sx_advance[g] + 2 * SX_PAD);
        [advances appendFormat:@"%s%.1ff", g ? "," : "", sx_advance[g]];
    }
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    uint8_t *plane = calloc(w, h);
    CGContextRef context = plane ? CGBitmapContextCreate(plane, w, h, 8, w, gray, (CGBitmapInfo)kCGImageAlphaNone) : NULL;
    CGColorSpaceRelease(gray);
    if (!context) { free(plane); return nil; }
    CGContextSetShouldSmoothFonts(context, false);
    for (size_t g = 0; g < n; g++) {
        memset(plane, 0, w * h);
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:context flipped:NO];
        NSPoint at = NSMakePoint(SX_PAD, floor(((double)h - (font.ascender - font.descender)) / 2) + 4);
        [[NSString stringWithFormat:@"%c", SX_SET[g]] drawAtPoint:at withAttributes:look];
        [NSGraphicsContext restoreGraphicsState];
        for (size_t i = 0; i < w * h; i++, total++) {
            word |= (uint32_t)((plane[i]+8)/17) << ((total & 7) * 4);
            if ((total & 7) == 7) { [ink appendFormat:@"%u,", word]; word = 0; }
        }
    }
    CGContextRelease(context);
    free(plane);
    [ink appendFormat:@"%u", word];
    return [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\nconstant int2 kCell = int2(%zu,%zu);\n"
            "constant float kAdvance[%zu] = {%@};\nconstant uint kInk[] = {%@};\n", w, h, n, advances, ink];
}

// `d` blends as WinMac's counter does. Nil leaves that one in place.
static id<MTLRenderPipelineState> silvex_hud_pipeline(MTLRenderPipelineDescriptor *d)
{
    NSError *e = nil;
    NSString *atlas = sx_atlas();
    id<MTLLibrary> library = atlas ? [device newLibraryWithSource:[atlas stringByAppendingString:SX_SOURCE] options:nil error:&e] : nil;
    d.vertexFunction = [library newFunctionWithName:@"sx_vertex"];
    d.fragmentFunction = [library newFunctionWithName:@"sx_fragment"];
    id<MTLRenderPipelineState> made = d.vertexFunction && d.fragmentFunction ? [device newRenderPipelineStateWithDescriptor:d error:&e] : nil;
    if (!made) fprintf(stderr, "winmac_metal: Silvex counter unavailable: %s\n", e.localizedDescription.UTF8String ?: "no font");
    return made;
}

// The whole Mac's GPU use, as Activity Monitor has it, read twice a second away from the frame. -1: not known.
static _Atomic int sx_gpu = -1;
static void sx_watch_gpu(void)
{
    static dispatch_source_t timer;
    if (timer) return;
    timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 2, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(timer, ^{
        static double mean = -1;
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
        if (!service) return;
        NSDictionary *facts = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, CFSTR("PerformanceStatistics"), NULL, 0));
        IOObjectRelease(service);
        NSNumber *use = [facts isKindOfClass:NSDictionary.class] ? facts[@"Device Utilization %"] : nil;
        if (![use isKindOfClass:NSNumber.class]) return;
        mean = mean < 0 ? use.doubleValue : mean * 0.6 + use.doubleValue * 0.4;
        atomic_store(&sx_gpu, (int)lround(MIN(100, MAX(0, mean))));
    });
    dispatch_resume(timer);
}

// The three existing 32-byte slots now hold adjacent fields. Reuse the old
// colour vector for their integer x positions. Allow two digits for FPS and
// CPU and three for GPU so 99–100 percent transitions never move the GPU label.
static float sx_field(struct fps_hud_uniform *hud, unsigned field, uint32_t *count,
                      float x, int value, const char *suffix)
{
    char text[20];
    if (value >= 0) snprintf(text, sizeof text, "%d%s", value, suffix);
    else snprintf(text, sizeof text, "--%s", suffix);
    float width = 0;
    for (const char *p = text; *p && *count < 32; p++) {
        const char *at = strchr(SX_SET, *p);
        uint8_t glyph = at ? (uint8_t)(at - SX_SET) : 0;
        hud->chars[32*field + (*count)++] = glyph;
        width += sx_advance[glyph];
    }
    unsigned digits = value < 0 ? 2 : value < 10 ? 1 : value < 100 ? 2 : 3;
    unsigned capacity = field == 2 ? 3 : 2;
    float room = digits < capacity ? sx_advance[0] * (capacity - digits) : 0;
    hud->color[field] = x + (field ? room : 0);
    return x + room + width;
}

static void sx_compact_hud(struct fps_hud_uniform *hud, double rate, double cpu, int gpu)
{
    memset(hud, 0, sizeof *hud);
    int frames = rate >= 0 ? (int)lround(MIN(rate, 999)) : -1;
    int load = cpu >= 0 ? (int)lround(MIN(cpu, 100)) : -1;
    float end = sx_field(hud, 0, &hud->count0, SX_PAD, frames, "fps");
    end = sx_field(hud, 1, &hud->count1, end + SX_GAP, load, "%cpu");
    end = sx_field(hud, 2, &hud->count2, end + SX_GAP, MIN(gpu,100), "%GPU");
    static float scale;
    if (!scale) { const char *e = getenv("WINMAC_METAL_HUD_SCALE"); int v = e ? atoi(e) : 0; scale = v >= 1 && v <= 6 ? (float)v / 2 : 1; }
    hud->rect[0] = hud->rect[1] = 20;
    hud->rect[2] = end + SX_PAD;
    hud->rect[3] = SX_HEIGHT;
    hud->inv_target[2] = 2;
    hud->inv_target[3] = scale;
}

static void silvex_fill_hud(struct fps_hud_uniform *hud, double real, double shown, double cpu, unsigned long long shaders)
{
    (void)shaders; // Shader queue reporting remains in the existing logs.
    sx_watch_gpu();
    sx_compact_hud(hud, shown >= 0 ? shown : real, cpu, atomic_load(&sx_gpu));
}
