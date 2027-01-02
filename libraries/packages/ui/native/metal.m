#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#if __has_include(<QuartzCore/CADisplayLink.h>)
#import <QuartzCore/CADisplayLink.h>
#endif
#include <math.h>
#include <stdatomic.h>
#include <pthread.h>
#include <simd/simd.h>

#include "ui.h"
#include "color.h"
#include "svg_render.h"
#include "shaders.h"

enum { ATLAS_SIZE = 2048, BUFFER_COUNT = 3, TEXTURE_LIMIT = 1024 };
// Leave room for the 4 MiB glyph atlas alongside the shared asset cache.
enum { ASSET_BUDGET = 28 * 1024 * 1024 };

typedef struct {
    simd_float4 box, clip, fill, stroke, uv, flags, geometry;
} Instance;

typedef struct { int x, y, w, h, left, top; } Glyph;

typedef struct {
    CFMutableDictionaryRef fonts;
    uint8_t *pixels;
    int x, y, row;
    int dirty_x0, dirty_y0, dirty_x1, dirty_y1;
    bool full;
    float scale;
} Atlas;

@interface InstarTexture : NSObject
@property(nonatomic, retain) id<MTLTexture> texture;
@property(nonatomic) uint64_t used;
@end
@implementation InstarTexture
- (void)dealloc {
    [_texture release];
    [super dealloc];
}
@end

static pthread_mutex_t texture_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSArray *, InstarTexture *> *textures;
static size_t texture_bytes, texture_users;
static uint64_t texture_clock;

typedef struct {
    id<MTLBuffer> instances;
    id<MTLCommandBuffer> submitted;
} FrameSlot;

typedef struct {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> pipeline;
    Atlas atlas;
    id<MTLTexture> mask;
    bool uses_textures;
    NSMutableData *instances;
    FrameSlot frames[BUFFER_COUNT];
    unsigned frame;
} Renderer;

static void renderer_release(Renderer r) {
    for (unsigned i = 0; i < BUFFER_COUNT; i++) {
        [r.frames[i].submitted release];
        [r.frames[i].instances release];
    }
    [r.instances release];
    if (r.uses_textures) {
        pthread_mutex_lock(&texture_lock);
        if (--texture_users == 0) {
            [textures release];
            textures = nil;
            texture_bytes = 0;
        }
        pthread_mutex_unlock(&texture_lock);
    }
    [r.mask release];
    if (r.atlas.fonts) CFRelease(r.atlas.fonts);
    free(r.atlas.pixels);
    [r.pipeline release];
    [r.queue release];
    [r.device release];
}

static bool renderer_init(Renderer *r, MTLPixelFormat format) {
    r->device = MTLCreateSystemDefaultDevice();
    r->queue = [r->device newCommandQueue];
    if (!r->queue) return false;
    NSError *error = nil;
    id<MTLLibrary> library = [r->device newLibraryWithSource:uiShaders options:nil error:&error];
    if (!library) {
        NSLog(@"Instar UI Metal shaders: %@", error);
        return false;
    }
    MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
    id<MTLFunction> vertex = [library newFunctionWithName:@"ui_vertex"];
    id<MTLFunction> fragment = [library newFunctionWithName:@"ui_fragment"];
    desc.vertexFunction = vertex;
    desc.fragmentFunction = fragment;
    MTLRenderPipelineColorAttachmentDescriptor *color = desc.colorAttachments[0];
    color.pixelFormat = format;
    color.blendingEnabled = YES;
    color.sourceRGBBlendFactor = MTLBlendFactorOne;
    color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    color.sourceAlphaBlendFactor = MTLBlendFactorOne;
    color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    r->pipeline = [r->device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!r->pipeline) NSLog(@"Instar UI Metal pipeline: %@", error);
    [fragment release];
    [vertex release];
    [desc release];
    [library release];
    MTLTextureDescriptor *mask = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
        width:ATLAS_SIZE height:ATLAS_SIZE mipmapped:NO];
    mask.storageMode = MTLStorageModePrivate;
    mask.usage = MTLTextureUsageShaderRead;
    r->mask = [r->device newTextureWithDescriptor:mask];
    r->atlas.pixels = calloc((size_t)ATLAS_SIZE, ATLAS_SIZE);
    r->atlas.fonts = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    pthread_mutex_lock(&texture_lock);
    if (texture_users++ == 0) textures = [[NSMutableDictionary alloc] init];
    r->uses_textures = true;
    pthread_mutex_unlock(&texture_lock);
    r->instances = [[NSMutableData alloc] init];
    return r->pipeline && r->mask && r->atlas.pixels && r->atlas.fonts;
}

static CTLineRef create_text_line(const char *value, size_t length, float size, int weight,
                           const char *family, size_t family_len, int slant) {
    CFStringRef string = CFStringCreateWithBytes(NULL, (const UInt8 *)value, (CFIndex)length,
                                                  kCFStringEncodingUTF8, false);
    if (!string) return NULL;
    CFStringRef name = family_len ? CFStringCreateWithBytes(NULL, (const UInt8 *)family, (CFIndex)family_len,
                                                           kCFStringEncodingUTF8, false) : NULL;
    CTFontRef font = name ? CTFontCreateWithName(name, size, NULL)
                         : CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, NULL);
    if (name) CFRelease(name);
    if (!font) {
        CFRelease(string);
        return NULL;
    }
    if (weight && weight != 400) {
        CGFloat mapped = (weight - 400) / (weight > 400 ? 600.0 : 400.0);
        NSDictionary *traits = @{(id)kCTFontWeightTrait: @(mapped)};
        NSDictionary *attributes = @{(id)kCTFontTraitsAttribute: traits};
        CTFontDescriptorRef base = CTFontCopyFontDescriptor(font);
        CTFontDescriptorRef desc = CTFontDescriptorCreateCopyWithAttributes(base, (CFDictionaryRef)attributes);
        CFRelease(base);
        CTFontRef styled = CTFontCreateWithFontDescriptor(desc, size, NULL);
        CFRelease(desc);
        if (styled) {
            CFRelease(font);
            font = styled;
        }
    }
    if (slant) {
        CTFontRef italic = CTFontCreateCopyWithSymbolicTraits(font, size, NULL, kCTFontItalicTrait, kCTFontItalicTrait);
        if (italic) {
            CFRelease(font);
            font = italic;
        }
    }
    const void *keys[] = {kCTFontAttributeName};
    const void *values[] = {font};
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef attributed = CFAttributedStringCreate(NULL, string, attrs);
    CTLineRef line = CTLineCreateWithAttributedString(attributed);
    CFRelease(attributed);
    CFRelease(attrs);
    CFRelease(font);
    CFRelease(string);
    return line;
}

enum { TEXT_SLOTS = 4096, TEXT_KEY_LIMIT = 512 };

typedef struct {
    CTLineRef line;
    size_t length, family_len;
    float size;
    int weight, slant;
    char bytes[TEXT_KEY_LIMIT];
} TextEntry;

static TextEntry text_cache[TEXT_SLOTS];
static pthread_mutex_t text_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t hash_text(uint32_t hash, const char *bytes, size_t length) {
    for (size_t i = 0; i < length; i++) hash = (hash ^ (uint8_t)bytes[i]) * 16777619u;
    return hash;
}

static CTLineRef text_line(const char *value, size_t length, float size, int weight,
                           const char *family, size_t family_len, int slant) {
    if (length > TEXT_KEY_LIMIT || family_len > TEXT_KEY_LIMIT - length) {
        @autoreleasepool { return create_text_line(value, length, size, weight, family, family_len, slant); }
    }
    uint32_t hash = hash_text(2166136261u, value, length);
    hash = hash_text(hash, family, family_len) ^ (uint32_t)size ^ (uint32_t)weight ^ ((uint32_t)slant << 16);
    TextEntry *entry = &text_cache[hash % TEXT_SLOTS];
    pthread_mutex_lock(&text_lock);
    CTLineRef line = entry->line;
    if (line && entry->length == length && entry->family_len == family_len && entry->size == size &&
        entry->weight == weight && entry->slant == slant && !memcmp(entry->bytes, value, length) &&
        !memcmp(entry->bytes + length, family, family_len)) {
        CFRetain(line);
    } else {
        @autoreleasepool { line = create_text_line(value, length, size, weight, family, family_len, slant); }
        if (line) {
            if (entry->line) CFRelease(entry->line);
            entry->line = (CTLineRef)CFRetain(line);
            entry->length = length;
            entry->family_len = family_len;
            entry->size = size;
            entry->weight = weight;
            entry->slant = slant;
            memcpy(entry->bytes, value, length);
            memcpy(entry->bytes + length, family, family_len);
        }
    }
    pthread_mutex_unlock(&text_lock);
    return line;
}

bool ui_add_font(const uint8_t *data, size_t length) {
    CFDataRef bytes = CFDataCreate(kCFAllocatorDefault, data, length);
    if (!bytes) return false;
    CGDataProviderRef provider = CGDataProviderCreateWithCFData(bytes);
    CGFontRef font = provider ? CGFontCreateWithDataProvider(provider) : NULL;
    CFErrorRef error = NULL;
    // Font descriptors created from in-memory data have no URL for process registration.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    bool ok = font && CTFontManagerRegisterGraphicsFont(font, &error);
#pragma clang diagnostic pop
    if (error) {
        ok = CFErrorGetCode(error) == kCTFontManagerErrorAlreadyRegistered;
        CFRelease(error);
    }
    if (font) CGFontRelease(font);
    if (provider) CGDataProviderRelease(provider);
    CFRelease(bytes);
    if (ok) {
        pthread_mutex_lock(&text_lock);
        for (size_t i = 0; i < TEXT_SLOTS; i++) {
            if (text_cache[i].line) CFRelease(text_cache[i].line);
            text_cache[i].line = NULL;
        }
        pthread_mutex_unlock(&text_lock);
    }
    return ok;
}

bool ui_dark_appearance(void) {
    @autoreleasepool {
        if ([NSApp effectiveAppearance]) {
            NSString *match = [[NSApp effectiveAppearance] bestMatchFromAppearancesWithNames:
                @[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
            return [match isEqualToString:NSAppearanceNameDarkAqua];
        }
        return [[[NSUserDefaults standardUserDefaults] stringForKey:@"AppleInterfaceStyle"] isEqualToString:@"Dark"];
    }
}

int64_t ui_measure_text(const char *value, size_t length, int size, int weight,
                        const char *family, size_t family_len, int slant) {
    if (!length) return 0;
    CTLineRef line = text_line(value, length, size, weight, family, family_len, slant);
    if (!line) return 0;
    CGFloat width = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
    CFRelease(line);
    return (int64_t)ceil(width);
}

static bool raster_glyph(Atlas *atlas, CTFontRef font, CGGlyph id, Glyph *glyph) {
    CGRect bounds;
    CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationDefault, &id, &bounds, 1);
    if (CGRectIsEmpty(bounds)) return true;
    float scale = atlas->scale;
    int left = (int)floor(CGRectGetMinX(bounds) * scale) - 1;
    int right = (int)ceil(CGRectGetMaxX(bounds) * scale) + 1;
    int bottom = (int)floor(CGRectGetMinY(bounds) * scale) - 1;
    int top = (int)ceil(CGRectGetMaxY(bounds) * scale) + 1;
    int width = right - left, height = top - bottom;
    if (width > ATLAS_SIZE || height > ATLAS_SIZE) return false;
    if (atlas->x + width > ATLAS_SIZE) {
        atlas->x = 0;
        atlas->y += atlas->row;
        atlas->row = 0;
    }
    if (atlas->y + height > ATLAS_SIZE) {
        atlas->full = true;
        return false;
    }

    // A separate mask keeps CoreGraphics' full-stride writes inside its allocation.
    size_t stride = ((size_t)width + 15) & ~(size_t)15;
    uint8_t *mask = calloc(stride, (size_t)height);
    if (!mask) return false;
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    CGContextRef ctx = CGBitmapContextCreate(mask, width, height, 8, stride, gray, (CGBitmapInfo)kCGImageAlphaNone);
    CGColorSpaceRelease(gray);
    if (!ctx) {
        free(mask);
        return false;
    }
    CGContextSetShouldSmoothFonts(ctx, false);
    CGContextSetShouldSubpixelPositionFonts(ctx, false);
    CGContextSetGrayFillColor(ctx, 1, 1);
    CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
    CGContextScaleCTM(ctx, scale, scale);
    CGPoint point = CGPointMake(-left / scale, -bottom / scale);
    CTFontDrawGlyphs(font, &id, &point, 1, ctx);
    CGContextRelease(ctx);
    for (int y = 0; y < height; y++) {
        memcpy(atlas->pixels + (atlas->y + y) * ATLAS_SIZE + atlas->x, mask + y * stride, (size_t)width);
    }
    free(mask);
    *glyph = (Glyph){atlas->x, atlas->y, width, height, left, top};
    atlas->dirty_x0 = MIN(atlas->dirty_x0, atlas->x);
    atlas->dirty_y0 = MIN(atlas->dirty_y0, atlas->y);
    atlas->dirty_x1 = MAX(atlas->dirty_x1, atlas->x + width);
    atlas->dirty_y1 = MAX(atlas->dirty_y1, atlas->y + height);
    atlas->x += width;
    if (height > atlas->row) atlas->row = height;
    return true;
}

static bool get_glyph(Atlas *atlas, CTFontRef font, NSMutableDictionary *glyphs, CGGlyph id, Glyph *glyph) {
    NSNumber *key = @((unsigned)id);
    NSValue *cached = glyphs[key];
    if (cached) {
        [cached getValue:glyph size:sizeof(*glyph)];
        return true;
    }
    *glyph = (Glyph){0};
    if (!raster_glyph(atlas, font, id, glyph)) return false;
    glyphs[key] = [NSValue value:glyph withObjCType:@encode(Glyph)];
    return true;
}

static simd_float4 vector_rect(UiRect r) { return (simd_float4){r.x, r.y, r.w, r.h}; }

static simd_float4 vector_color(uint32_t rgba) {
    UiColor c = ui_color_linear(rgba);
    return (simd_float4){c.r, c.g, c.b, c.a};
}

static Instance shape(UiDraw d) {
    return (Instance){
        .box = vector_rect(d.box), .clip = vector_rect(d.clip),
        .fill = vector_color(d.fill), .stroke = vector_color(d.stroke),
        .flags = {d.kind, d.radius, d.border, d.blur},
        .geometry = {d.first_clip, ui_clip_end(d), d.curve, d.size},
        .uv = {d.kind == UI_GRADIENT ? d.size : 0, 0, 0, 0},
    };
}

static bool text_instances(NSMutableData *data, Atlas *atlas, UiDraw d) {
    size_t family_len = (size_t)d.blur;
    CTLineRef line = text_line(d.label + family_len, d.length - family_len, d.size, (int)d.border,
                               d.label, family_len, (int)d.radius);
    if (!line) return false;
    NSArray *runs = (NSArray *)CTLineGetGlyphRuns(line);
    bool ok = true;
    const Instance base = shape(d);
    for (id object in runs) {
        CTRunRef run = (CTRunRef)object;
        CTFontRef font = CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
        NSMutableDictionary *glyphs = (NSMutableDictionary *)CFDictionaryGetValue(atlas->fonts, font);
        if (!glyphs) {
            glyphs = [NSMutableDictionary dictionary];
            CFDictionarySetValue(atlas->fonts, font, glyphs);
        }
        const CGGlyph *ids = CTRunGetGlyphsPtr(run);
        const CGPoint *positions = CTRunGetPositionsPtr(run);
        CFIndex count = CTRunGetGlyphCount(run);
        for (CFIndex i = 0; i < count; i++) {
            CGGlyph id;
            CGPoint pos;
            if (ids) id = ids[i];
            else CTRunGetGlyphs(run, CFRangeMake(i, 1), &id);
            if (positions) pos = positions[i];
            else CTRunGetPositions(run, CFRangeMake(i, 1), &pos);
            Glyph glyph;
            if (!get_glyph(atlas, font, glyphs, id, &glyph)) { ok = false; break; }
            if (!glyph.w) continue;
            float scale = atlas->scale;
            float x = round((d.box.x + pos.x) * scale) / scale;
            float y = round((d.box.y - pos.y) * scale) / scale;
            Instance item = base;
            item.box = (simd_float4){x + glyph.left / scale, y - glyph.top / scale,
                                     glyph.w / scale, glyph.h / scale};
            item.uv = (simd_float4){glyph.x, glyph.y, glyph.w, glyph.h} / (float)ATLAS_SIZE;
            [data appendBytes:&item length:sizeof(item)];
        }
        if (!ok) break;
    }
    CFRelease(line);
    return ok;
}

static NSImage *raw_image(UiDraw draw) {
    int w, h;
    uint8_t *pixels = ui_decode_rgba(draw, &w, &h);
    if (!pixels) return nil;
    NSData *data = [NSData dataWithBytesNoCopy:pixels length:(size_t)w * h * 4 freeWhenDone:YES];
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((CFDataRef)data);
    if (!provider) return nil;
    CGColorSpaceRef color = CGColorSpaceCreateDeviceRGB();
    CGImageRef bitmap = CGImageCreate(w, h, 8, 32, w * 4, color, (CGBitmapInfo)kCGImageAlphaPremultipliedLast,
                                      provider, NULL, true, kCGRenderingIntentDefault);
    CGColorSpaceRelease(color);
    CGDataProviderRelease(provider);
    if (!bitmap) return nil;
    NSImage *image = [[[NSImage alloc] initWithCGImage:bitmap size:NSMakeSize(w, h)] autorelease];
    CGImageRelease(bitmap);
    return image;
}

static NSImage *load_image(UiDraw d) {
    if (d.kind == UI_RGBA_IMAGE) return raw_image(d);
    char *path = ui_copy_path(d);
    if (!path) return nil;
    NSString *name = [NSString stringWithUTF8String:path];
    free(path);
    NSData *data = name ? [NSData dataWithContentsOfFile:name] : nil;
    return data.length ? [[[NSImage alloc] initWithData:data] autorelease] : nil;
}

static void path_op(void *context, char command, const double *p) {
    CGContextRef ctx = context;
    switch (command) {
    case 'M': CGContextMoveToPoint(ctx, p[0], p[1]); break;
    case 'L': CGContextAddLineToPoint(ctx, p[0], p[1]); break;
    case 'C': CGContextAddCurveToPoint(ctx, p[0], p[1], p[2], p[3], p[4], p[5]); break;
    case 'Q': CGContextAddQuadCurveToPoint(ctx, p[0], p[1], p[2], p[3]); break;
    case 'Z': CGContextClosePath(ctx); break;
    }
}

static void *svg_begin(uint32_t *pixels, int w, int h) {
    CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!color) return NULL;
    CGContextRef ctx = CGBitmapContextCreate(pixels, w, h, 8, w * 4, color,
        kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(color);
    if (ctx) {
        CGContextTranslateCTM(ctx, 0, h);
        CGContextScaleCTM(ctx, 1, -1);
    }
    return ctx;
}

static bool svg_draw(void *canvas, SvgMatrix m, const SvgSegment *path, size_t count, SvgStyle style) {
    CGContextRef ctx = canvas;
    CGContextSaveGState(ctx);
    CGContextConcatCTM(ctx, CGAffineTransformMake(m.a, m.b, m.c, m.d, m.x, m.y));
    CGContextBeginPath(ctx);
    for (size_t i = 0; i < count; i++) path_op(ctx, path[i].op, path[i].p);
    UiColor fill = ui_color(style.fill), stroke = ui_color(style.stroke);
    bool stroked = stroke.a > 0 && style.width > 0;
    if (stroked) {
        CGContextSetRGBStrokeColor(ctx, stroke.r, stroke.g, stroke.b, stroke.a);
        CGContextSetLineWidth(ctx, style.width);
        CGContextSetLineCap(ctx, (CGLineCap)style.cap);
        CGContextSetLineJoin(ctx, (CGLineJoin)style.join);
        CGContextSetMiterLimit(ctx, style.miter_limit);
    }
    if (fill.a > 0) {
        CGContextSetRGBFillColor(ctx, fill.r, fill.g, fill.b, fill.a);
        CGPathDrawingMode mode = style.even_odd ? (stroked ? kCGPathEOFillStroke : kCGPathEOFill)
                                                : (stroked ? kCGPathFillStroke : kCGPathFill);
        CGContextDrawPath(ctx, mode);
    } else if (stroked) {
        CGContextStrokePath(ctx);
    }
    CGContextRestoreGState(ctx);
    return true;
}

static void svg_end(void *canvas) {
    CGContextFlush(canvas);
    CGContextRelease(canvas);
}

const SvgBackend ui_svg_backend = {svg_begin, svg_draw, svg_end};

static bool paint_path(CGContextRef ctx, UiDraw draw, size_t width, size_t height) {
    CGContextTranslateCTM(ctx, 0, height);
    CGContextScaleCTM(ctx, width / draw.box.w, -(CGFloat)height / draw.box.h);
    CGContextTranslateCTM(ctx, -draw.box.x, -draw.box.y);
    if (!ui_trace_path(draw, path_op, ctx)) return false;
    UiColor color = ui_color(draw.fill);
    if (draw.border > 0) {
        CGContextSetRGBStrokeColor(ctx, color.r, color.g, color.b, color.a);
        CGContextSetLineWidth(ctx, draw.border / 1000);
        CGContextStrokePath(ctx);
    } else {
        CGContextSetRGBFillColor(ctx, color.r, color.g, color.b, color.a);
        CGContextFillPath(ctx);
    }
    return true;
}

static void paint_asset_image(CGContextRef ctx, UiDraw d, float scale, size_t width, size_t height, NSImage *image) {
    NSGraphicsContext *graphics = [NSGraphicsContext graphicsContextWithCGContext:ctx flipped:NO];
    UiRect viewport = {0, 0, width, height};
    UiRect fit = ui_fit_image(viewport, image.size.width * scale, image.size.height * scale, (int)d.size);
    [NSGraphicsContext saveGraphicsState];
    [NSGraphicsContext setCurrentContext:graphics];
    [image drawInRect:NSMakeRect(fit.x, fit.y, fit.w, fit.h)
             fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:ui_asset_opacity(d)];
    [NSGraphicsContext restoreGraphicsState];
}

static id<MTLTexture> upload_texture(id<MTLDevice> device, MTLPixelFormat format,
                                     size_t w, size_t h, const void *pixels) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                  width:w height:h mipmapped:NO];
    id<MTLTexture> texture = [[device newTextureWithDescriptor:desc] autorelease];
    uint8_t *linear = malloc(w * h * 4);
    if (!texture || !linear) {
        free(linear);
        return nil;
    }
    memcpy(linear, pixels, w * h * 4);
    for (size_t i = 0; i < w * h; i++) ui_linearize_pixel(linear + 4 * i);
    [texture replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:linear bytesPerRow:w * 4];
    free(linear);
    return texture;
}

static id<MTLTexture> asset_texture(id<MTLDevice> device, UiDraw d, float scale) {
    if (d.kind == UI_SVG || d.kind == UI_SVG_PATH) {
        SvgImage *svg = ui_svg_image(d, scale, &ui_svg_backend);
        if (!svg) return nil;
        id<MTLTexture> texture = upload_texture(device, MTLPixelFormatBGRA8Unorm_sRGB, ui_svg_width(svg),
                                                ui_svg_height(svg), ui_svg_pixels(svg));
        ui_svg_release(svg);
        return texture;
    }
    if (d.kind == UI_RGBA_IMAGE && (d.image_handle || d.size == UI_IMAGE_REPEAT)) {
        int w, h;
        uint8_t *pixels = ui_decode_rgba(d, &w, &h);
        if (!pixels) return nil;
        id<MTLTexture> texture = upload_texture(device, MTLPixelFormatRGBA8Unorm_sRGB, w, h, pixels);
        free(pixels);
        return texture;
    }
    NSImage *image = d.kind == UI_PATH ? nil : load_image(d);
    if (d.kind != UI_PATH && (!image || image.size.width <= 0 || image.size.height <= 0)) return nil;
    size_t w = (size_t)fmin(4096, ceil(d.box.w * scale));
    size_t h = (size_t)fmin(4096, ceil(d.box.h * scale));
    if (!w || !h) return nil;
    CGColorSpaceRef color = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(NULL, w, h, 8, w * 4, color, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(color);
    if (!ctx) return nil;
    if (image) {
        paint_asset_image(ctx, d, scale, w, h, image);
    } else if (!paint_path(ctx, d, w, h)) {
        CGContextRelease(ctx);
        return nil;
    }
    id<MTLTexture> texture = upload_texture(device, MTLPixelFormatRGBA8Unorm_sRGB, w, h, CGBitmapContextGetData(ctx));
    CGContextRelease(ctx);
    return texture;
}

static void draw_instances(id<MTLRenderCommandEncoder> encoder, NSUInteger first, NSUInteger count) {
    if (count) {
        [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4
                  instanceCount:count baseInstance:first];
    }
}

static NSArray *texture_key(id<MTLDevice> device, UiDraw d, float scale, bool own_source) {
    NSValue *owner = [NSValue valueWithPointer:device];
    if (d.image_handle) return @[owner, @(d.image_handle)];
    NSData *content = own_source ? [NSData dataWithBytes:d.label length:d.length] :
        [NSData dataWithBytesNoCopy:(void *)d.label length:d.length freeWhenDone:NO];
    if (d.kind == UI_PATH)
        return @[owner, @(d.kind), @(scale), @(d.box.w), @(d.box.h), @(d.box.x), @(d.box.y), @(d.border), @(d.fill), content];
    return @[owner, @(d.kind), @(scale), @(d.box.w), @(d.box.h), @(d.size),
        @(d.kind <= UI_SVG_PATH ? 0 : d.border), @(d.radius), @(d.fill), @(d.stroke), content];
}

static void evict_texture(void) {
    NSArray *oldest = nil;
    uint64_t stamp = UINT64_MAX;
    for (NSArray *key in textures) {
        InstarTexture *item = textures[key];
        if (item.used < stamp) {
            oldest = key;
            stamp = item.used;
        }
    }
    texture_bytes -= textures[oldest].texture.allocatedSize;
    [textures removeObjectForKey:oldest];
}

static id<MTLTexture> cached_texture(Renderer *r, UiDraw draw, float scale) {
    NSArray *key = texture_key(r->device, draw, scale, false);
    pthread_mutex_lock(&texture_lock);
    InstarTexture *entry = textures[key];
    if (entry) {
        entry.used = ++texture_clock;
        id<MTLTexture> texture = [[entry.texture retain] autorelease];
        pthread_mutex_unlock(&texture_lock);
        return texture;
    }

    id<MTLTexture> texture = asset_texture(r->device, draw, scale);
    if (texture) {
        ui_render_metrics.texture_allocations++;
        size_t size = texture.allocatedSize;
        if (size <= ASSET_BUDGET) {
            while (texture_bytes + size > ASSET_BUDGET || textures.count >= TEXTURE_LIMIT) evict_texture();
            entry = [[InstarTexture alloc] init];
            entry.texture = texture;
            entry.used = ++texture_clock;
            textures[draw.image_handle ? key : texture_key(r->device, draw, scale, true)] = entry;
            [entry release];
            texture_bytes += size;
        }
    }
    pthread_mutex_unlock(&texture_lock);
    return texture;
}

static void reset_atlas(Atlas *atlas, float scale) {
    CFDictionaryRemoveAllValues(atlas->fonts);
    atlas->x = atlas->y = atlas->row = 0;
    atlas->dirty_x0 = atlas->dirty_y0 = ATLAS_SIZE;
    atlas->dirty_x1 = atlas->dirty_y1 = 0;
    atlas->full = false;
    atlas->scale = scale;
}

static bool upload_atlas(Renderer *r, id<MTLCommandBuffer> commands) {
    Atlas *a = &r->atlas;
    if (a->dirty_x1 <= a->dirty_x0) return true;
    size_t width = a->dirty_x1 - a->dirty_x0, height = a->dirty_y1 - a->dirty_y0;
    size_t stride = (width + 255) & ~(size_t)255;
    id<MTLBuffer> staging = [r->device newBufferWithLength:stride * height options:MTLResourceStorageModeShared];
    if (!staging) return false;
    for (size_t y = 0; y < height; y++) {
        memcpy((uint8_t *)staging.contents + y * stride,
            a->pixels + (a->dirty_y0 + y) * ATLAS_SIZE + a->dirty_x0, width);
    }
    // Queue the upload ahead of sampling, after all earlier frames on this queue.
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:stride sourceBytesPerImage:0
        sourceSize:MTLSizeMake(width, height, 1) toTexture:r->mask destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(a->dirty_x0, a->dirty_y0, 0)];
    [blit endEncoding];
    [staging release];
    if (!blit) return false;
    a->dirty_x0 = a->dirty_y0 = ATLAS_SIZE;
    a->dirty_x1 = a->dirty_y1 = 0;
    ui_render_metrics.atlas_uploads++;
    return true;
}

static bool collect_instances(Renderer *r, float scale, const UiDraw *draws, size_t count,
                              NSMutableArray<NSNumber *> *asset_indices, NSMutableArray *assets) {
    r->instances.length = 0;
    [asset_indices removeAllObjects];
    [assets removeAllObjects];
    for (size_t i = 0; i < count; i++) {
        UiDraw d = draws[i];
        if (d.clip.w <= 0 || d.clip.h <= 0) continue;
        if (d.kind == UI_TEXT) {
            if (d.length && !text_instances(r->instances, &r->atlas, d)) return false;
        } else if (d.box.w > 0 && d.box.h > 0) {
            Instance item = shape(d);
            if (d.kind >= UI_SVG && d.kind <= UI_PATH) {
                if (!d.length && !d.image_handle) continue;
                uint64_t start = ui_render_metrics.enabled ? ui_frame_clock() : 0;
                id<MTLTexture> texture = cached_texture(r, d, scale);
                if (start) ui_render_metrics.upload_ns += ui_frame_clock() - start;
                if (!texture) continue;
                [asset_indices addObject:@(r->instances.length / sizeof(Instance))];
                [assets addObject:texture];
                item.uv = (simd_float4){0, 0, 1, 1};
                bool repeat = d.kind == UI_RGBA_IMAGE && d.size == UI_IMAGE_REPEAT;
                item.flags.y = d.kind == UI_PATH ? 0 : d.blur;
                item.flags.z = repeat || d.image_handle || d.kind <= UI_SVG_PATH ? ui_asset_opacity(d) : 1;
                item.flags.w = repeat ? 1 : 0;
                if (repeat) {
                    item.uv = (simd_float4){0, 0, d.box.w / texture.width, d.box.h / texture.height};
                } else if (d.image_handle) {
                    UiRect fit = ui_fit_image(d.box, texture.width, texture.height, (int)d.size);
                    item.uv = (simd_float4){(d.box.x - fit.x) / fit.w, (d.box.y - fit.y) / fit.h,
                        d.box.w / fit.w, d.box.h / fit.h};
                    item.flags.w = 2;
                }
            }
            [r->instances appendBytes:&item length:sizeof(item)];
        }
    }
    return true;
}

static FrameSlot *acquire_slot(Renderer *r, size_t bytes) {
    FrameSlot *slot = &r->frames[r->frame++ % BUFFER_COUNT];
    [slot->submitted waitUntilCompleted];
    [slot->submitted release];
    slot->submitted = nil;
    if (bytes > slot->instances.length) {
        size_t capacity = 64 * 1024;
        while (capacity < bytes) capacity *= 2;
        id<MTLBuffer> next = [r->device newBufferWithLength:capacity options:MTLResourceStorageModeShared];
        if (!next) return NULL;
        [slot->instances release];
        slot->instances = next;
        ui_render_metrics.instance_allocations++;
    }
    return slot;
}

static bool render(Renderer *r, id<MTLCommandBuffer> commands, id<MTLTexture> target,
                   float scale, const UiDraw *draws, size_t count) {
    if (!commands || !target) return false;
    if (r->atlas.scale != scale) reset_atlas(&r->atlas, scale);
    NSMutableArray<NSNumber *> *asset_indices = [NSMutableArray array];
    NSMutableArray *assets = [NSMutableArray array];
    if (!collect_instances(r, scale, draws, count, asset_indices, assets)) {
        if (!r->atlas.full) return false;
        reset_atlas(&r->atlas, scale);
        if (!collect_instances(r, scale, draws, count, asset_indices, assets)) return false;
    }

    uint64_t start = ui_render_metrics.enabled ? ui_frame_clock() : 0;
    size_t bytes = r->instances.length;
    size_t clip_count = 0;
    for (size_t i = 0; i < count; i++)
        if (ui_clip_end(draws[i]) > clip_count) clip_count = ui_clip_end(draws[i]);
    size_t clip_bytes = clip_count * sizeof(UiRoundedClip);
    FrameSlot *slot = acquire_slot(r, bytes ? bytes + (clip_bytes ? clip_bytes : sizeof(UiRoundedClip)) : 0);
    if (!slot || !upload_atlas(r, commands)) return false;
    if (bytes) memcpy(slot->instances.contents, r->instances.bytes, bytes);
    if (bytes && clip_bytes) memcpy((uint8_t *)slot->instances.contents + bytes, draws[0].clips, clip_bytes);
    if (start) ui_render_metrics.upload_ns += ui_frame_clock() - start;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (bytes) {
        simd_float3 screen = {(float)target.width / scale, (float)target.height / scale, scale};
        [encoder setRenderPipelineState:r->pipeline];
        [encoder setVertexBuffer:slot->instances offset:0 atIndex:0];
        [encoder setVertexBytes:&screen length:sizeof(screen) atIndex:1];
        [encoder setFragmentBuffer:slot->instances offset:0 atIndex:0];
        [encoder setFragmentBytes:&screen length:sizeof(screen) atIndex:1];
        [encoder setFragmentBuffer:slot->instances offset:bytes atIndex:2];
        [encoder setFragmentTexture:r->mask atIndex:0];
        [encoder setFragmentTexture:r->mask atIndex:1];
        NSUInteger first = 0;
        for (NSUInteger i = 0; i < assets.count; i++) {
            NSUInteger index = asset_indices[i].unsignedIntegerValue;
            draw_instances(encoder, first, index - first);
            [encoder setFragmentTexture:assets[i] atIndex:1];
            draw_instances(encoder, index, 1);
            first = index + 1;
        }
        draw_instances(encoder, first, bytes / sizeof(Instance) - first);
    }
    [encoder endEncoding];
    if (encoder) slot->submitted = [commands retain];
    return encoder != nil;
}

bool ui_capture(const char *path, int width, int height, int scale, const UiDraw *draws, size_t count) {
    @autoreleasepool {
        Renderer r = {0};
        if (!renderer_init(&r, MTLPixelFormatRGBA8Unorm_sRGB)) {
            renderer_release(r);
            return false;
        }
        NSUInteger w = (NSUInteger)width * scale, h = (NSUInteger)height * scale;
        NSUInteger stride = (w * 4 + 255) & ~(NSUInteger)255;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB
                                                                                      width:w height:h mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> texture = [r.device newTextureWithDescriptor:desc];
        id<MTLBuffer> pixels = [r.device newBufferWithLength:stride * h options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> commands = [r.queue commandBuffer];
        bool ok = pixels && render(&r, commands, texture, scale, draws, count);
        if (ok) {
            id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
            [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(w, h, 1) toBuffer:pixels destinationOffset:0
            destinationBytesPerRow:stride destinationBytesPerImage:stride * h];
            [blit endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            ok = blit && commands.status == MTLCommandBufferStatusCompleted;
            if (!ok) NSLog(@"Instar UI Metal capture: %@", commands.error);
            if (ok) {
                uint8_t *rgba = pixels.contents;
                for (NSUInteger y = 0; y < h; y++) {
                    for (NSUInteger x = 0; x < w; x++) {
                        uint8_t *p = rgba + y * stride + 4 * x;
                        ui_straight_pixel(p);
                    }
                }
                ok = ui_png(path, (int)w, (int)h, rgba, stride);
            }
        }
        [pixels release];
        [texture release];
        renderer_release(r);
        return ok;
    }
}

@interface InstarView : NSView
@property(nonatomic) UiEventTarget events;
@property(nonatomic) BOOL paced;
@property(nonatomic) int scrollModifiers;
@property(nonatomic) double scrollX, scrollY;
@property(nonatomic, retain) NSTrackingArea *tracking;
@end

static int modifiers(NSEvent *event) {
    NSEventModifierFlags flags = event.modifierFlags;
    return !!(flags & NSEventModifierFlagShift) |
        (!!(flags & NSEventModifierFlagControl) << 1) |
        (!!(flags & NSEventModifierFlagOption) << 2) |
        (!!(flags & NSEventModifierFlagCommand) << 3) |
        (!!(flags & NSEventModifierFlagFunction) << 5);
}

static void post_modified_text(UiEventTarget target, int kind, NSString *value, int flags) {
    NSData *data = [value dataUsingEncoding:NSUTF8StringEncoding];
    if (data) ui_post(target, kind, 0, 0, flags, data.length ? data.bytes : "", data.length);
}

static NSString *pasteboard_text(void) {
    return [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
}

static void post_clipboard(UiEventTarget target, NSString *value) {
    NSData *data = [value dataUsingEncoding:NSUTF8StringEncoding];
    ui_post(target, UI_CLIPBOARD, data != nil, 0, 0, data.length ? data.bytes : "", data.length);
}

static void post_text(UiEventTarget target, int kind, NSString *value) {
    post_modified_text(target, kind, value, 0);
}

@implementation InstarView
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (void)updateTrackingAreas {
    if (self.tracking) [self removeTrackingArea:self.tracking];
    self.tracking = [[[NSTrackingArea alloc] initWithRect:NSZeroRect
        options:NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
          owner:self userInfo:nil] autorelease];
    [self addTrackingArea:self.tracking];
    [super updateTrackingAreas];
}

- (void)dealloc {
    if (_tracking) [self removeTrackingArea:_tracking];
    [_tracking release];
    [super dealloc];
}

- (void)postMouse:(NSEvent *)event kind:(int)kind delta:(int)delta {
    NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    ui_post(self.events, kind, (int)floor(point.x), (int)floor(point.y), delta, "", 0);
}

- (void)flagsChanged:(NSEvent *)event {
    self.scrollModifiers = modifiers(event);
    ui_post(self.events, UI_MODIFIERS, 0, 0, self.scrollModifiers, "", 0);
}
- (void)mouseMoved:(NSEvent *)event { [self postMouse:event kind:UI_POINTER delta:modifiers(event)]; }
- (void)mouseEntered:(NSEvent *)event { [self mouseMoved:event]; }
- (void)mouseExited:(NSEvent *)event {
    ui_post(self.events, UI_LEAVE, 0, 0, modifiers(event), "", 0);
}
- (void)postButton:(NSEvent *)event kind:(int)kind {
    int flags = MIN(event.buttonNumber, 15) | (modifiers(event) << 4) | ((int)MIN(event.clickCount, 255) << 12);
    [self postMouse:event kind:kind delta:flags];
}
- (void)mouseDown:(NSEvent *)event { [self postButton:event kind:UI_PRESS]; }
- (void)rightMouseDown:(NSEvent *)event { [self mouseDown:event]; }
- (void)otherMouseDown:(NSEvent *)event { [self mouseDown:event]; }
- (void)mouseUp:(NSEvent *)event { [self postButton:event kind:UI_RELEASE]; }
- (void)rightMouseUp:(NSEvent *)event { [self mouseUp:event]; }
- (void)otherMouseUp:(NSEvent *)event { [self mouseUp:event]; }
- (void)mouseDragged:(NSEvent *)event { [self mouseMoved:event]; }
- (void)rightMouseDragged:(NSEvent *)event { [self mouseMoved:event]; }
- (void)otherMouseDragged:(NSEvent *)event { [self mouseMoved:event]; }
- (void)scrollWheel:(NSEvent *)event {
    double scale = event.hasPreciseScrollingDeltas ? 1 : 24;
    double dx = -event.scrollingDeltaX * scale, dy = -event.scrollingDeltaY * scale;
    int flags = modifiers(event);
    if (flags != self.scrollModifiers) {
        self.scrollModifiers = flags;
        ui_post(self.events, UI_MODIFIERS, 0, 0, flags, "", 0);
    }
    double units = self.paced ? 1024 : 1;
    double x = dx * units + self.scrollX, y = dy * units + self.scrollY;
    int movementX = (int)lround(x), movementY = (int)lround(y);
    self.scrollX = x - movementX;
    self.scrollY = y - movementY;
    if (!movementX && !movementY) return;
    if (self.paced) {
        NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
        char horizontal[24];
        int length = snprintf(horizontal, sizeof(horizontal), "%d", movementX);
        ui_post(self.events, UI_PRECISE_SCROLL, (int)floor(point.x), (int)floor(point.y), movementY, horizontal, length);
    } else {
        if (movementY) [self postMouse:event kind:UI_WHEEL delta:movementY];
        if (movementX) [self postMouse:event kind:UI_WHEEL_X delta:movementX];
    }
}

- (BOOL)performKeyEquivalent:(NSEvent *)event {
    if (!(event.modifierFlags & NSEventModifierFlagCommand)) return NO;
    NSString *key = event.charactersIgnoringModifiers.lowercaseString;
    if ([key isEqualToString:@"v"]) {
        NSString *value = pasteboard_text();
        if (self.paced) post_clipboard(self.events, value);
        post_text(self.events, UI_INSERT, value);
    } else if ([key isEqualToString:@"c"]) {
        post_text(self.events, UI_KEY, @"copy");
    } else if ([key isEqualToString:@"x"]) {
        post_text(self.events, UI_KEY, @"cut");
    } else if ([key isEqualToString:@"w"] || [key isEqualToString:@"q"]) {
        [self.window performClose:self];
    } else {
        return NO;
    }
    return YES;
}

- (void)keyDown:(NSEvent *)event {
    int flags = modifiers(event) | (event.isARepeat ? 16 : 0);
    NSString *value = (flags & 10) ? event.charactersIgnoringModifiers : event.characters;
    if (!value.length) return;
    unichar c = [value characterAtIndex:0];
    NSString *key = nil;
    switch (c) {
    case 8: case 127: key = @"backspace"; break;
    case '\n': case '\r': case NSEnterCharacter: key = @"return"; break;
    case 27: key = @"escape"; break;
    case '\t': case NSBackTabCharacter: key = @"tab"; break;
    case NSDeleteFunctionKey: key = @"delete"; break;
    case NSLeftArrowFunctionKey: key = @"left"; break;
    case NSRightArrowFunctionKey: key = @"right"; break;
    case NSUpArrowFunctionKey: key = @"up"; break;
    case NSDownArrowFunctionKey: key = @"down"; break;
    case NSHomeFunctionKey: key = @"home"; break;
    case NSEndFunctionKey: key = @"end"; break;
    case NSPageUpFunctionKey: key = @"pageup"; break;
    case NSPageDownFunctionKey: key = @"pagedown"; break;
    default: break;
    }
    if (key || (flags & 10)) {
        post_modified_text(self.events, UI_KEY, key ?: value, flags);
    } else if (c >= 32 && (c < 0xf700 || c > 0xf8ff)) {
        post_modified_text(self.events, UI_INSERT, value, flags);
    }
}
@end

@interface InstarWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic) BOOL closed;
@end
@implementation InstarWindowDelegate
- (void)windowDidBecomeKey:(NSNotification *)notification {
    NSWindow *window = notification.object;
    InstarView *view = (InstarView *)window.contentView;
    if (view.paced) post_clipboard(view.events, pasteboard_text());
}
- (void)windowWillClose:(NSNotification *)notification {
    (void)notification;
    self.closed = YES;
}
@end

// The root Instar actor pumps the window on the process main thread.
typedef struct UiMetalWindow {
    struct UiMetalWindow *next;
    int64_t id;
    NSWindow *window;
    InstarView *view;
    InstarWindowDelegate *delegate;
    CAMetalLayer *layer;
    Renderer renderer;
    float scale;
    int width, height;
    bool visible;
} UiMetalWindow;

static UiMetalWindow *windows;
static UiMetalWindow *selected;

bool ui_select_window(int64_t id) {
    selected = windows;
    while (selected && selected->id != id) selected = selected->next;
    return selected != NULL;
}

static bool update_viewport(void) {
    NSRect bounds = selected->view.bounds;
    int width = (int)floor(bounds.size.width), height = (int)floor(bounds.size.height);
    float scale = (float)selected->window.backingScaleFactor;
    bool visible = (selected->window.occlusionState & NSWindowOcclusionStateVisible) != 0;
    if (width == selected->width && height == selected->height && scale == selected->scale && visible == selected->visible)
        return true;
    selected->layer.contentsScale = scale;
    selected->layer.drawableSize = [selected->view convertSizeToBacking:NSMakeSize(width, height)];
    if (!ui_post(selected->view.events, UI_RESIZE, width, height, (int)lroundf(scale * 1000), "", 0)) return false;
    selected->width = width;
    selected->height = height;
    selected->scale = scale;
    selected->visible = visible;
    return true;
}

bool ui_open(const char *title, int width, int height, UiEventTarget target, int64_t id, bool unified_titlebar) {
    if (![NSThread isMainThread] || ui_select_window(id)) return false;
    selected = calloc(1, sizeof(*selected));
    if (!selected) return false;
    selected->id = id;
    selected->next = windows;
    windows = selected;
    @autoreleasepool {
        if (!renderer_init(&selected->renderer, MTLPixelFormatBGRA8Unorm_sRGB)) {
            ui_close();
            return false;
        }
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        [app finishLaunching];

        NSRect frame = NSMakeRect(0, 0, width, height);
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        if (unified_titlebar) style |= NSWindowStyleMaskFullSizeContentView;
        selected->window = [[NSWindow alloc] initWithContentRect:frame styleMask:style
              backing:NSBackingStoreBuffered defer:NO];
        if (unified_titlebar) {
            selected->window.titlebarAppearsTransparent = YES;
            selected->window.titleVisibility = NSWindowTitleHidden;
        }
        selected->window.releasedWhenClosed = NO;
        selected->window.title = [NSString stringWithUTF8String:title];
        selected->window.contentMinSize = NSMakeSize(420, 300);
        selected->window.acceptsMouseMovedEvents = YES;
        selected->delegate = [[InstarWindowDelegate alloc] init];
        selected->window.delegate = selected->delegate;
        selected->view = [[InstarView alloc] initWithFrame:frame];
        selected->view.events = target;
        selected->view.paced = id != 0;
        selected->layer = [CAMetalLayer layer];
        selected->layer.device = selected->renderer.device;
        selected->layer.pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
        selected->layer.opaque = YES;
        selected->layer.displaySyncEnabled = YES;
        selected->view.wantsLayer = YES;
        selected->view.layer = selected->layer;
        selected->window.contentView = selected->view;
        [selected->window makeFirstResponder:selected->view];
        [selected->window center];
        [selected->window makeKeyAndOrderFront:nil];
        [app activate];
        if (update_viewport()) return true;
        ui_close();
        return false;
    }
}

void ui_activate(bool force) {
    NSApplication *app = [NSApplication sharedApplication];
    if (@available(macOS 14.0, *)) {
        [app activate];
    } else {
        [app activateIgnoringOtherApps:force];
    }
}

void ui_configure(bool resizable, int min_width, int min_height) {
    if (!selected || !selected->window) return;
    selected->window.contentMinSize = NSMakeSize(min_width, min_height);
    if (!resizable) selected->window.styleMask &= ~NSWindowStyleMaskResizable;
}

enum { FRAME_TICK = 15431, FRAME_WAKE };

static bool frame_event(NSEvent *event, short subtype) {
    return event.type == NSEventTypeApplicationDefined && event.subtype == subtype;
}

static void post_frame_event(short subtype) {
    NSEvent *event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint
        modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:subtype data1:0 data2:0];
    [NSApp postEvent:event atStart:NO];
}

static void dispatch_event(NSEvent *event) {
    if (frame_event(event, FRAME_TICK) || frame_event(event, FRAME_WAKE)) return;
    NSView *view = event.window.contentView;
    if (event.type == NSEventTypeKeyDown && [view isKindOfClass:[InstarView class]] &&
        [(InstarView *)view performKeyEquivalent:event]) return;
    [NSApp sendEvent:event];
}

static atomic_bool waiting_for_frame, work_pending, wake_queued;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
static CADisplayLink *screen_link;
#else
static id screen_link;
#endif
static NSScreen *paced_screen;
static CVDisplayLinkRef fallback_link;
static bool tick_queued;

static void signal_tick(void) {
    if (!tick_queued && atomic_load(&waiting_for_frame) && atomic_load(&work_pending)) {
        tick_queued = true;
        post_frame_event(FRAME_TICK);
    }
}

#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
@interface InstarDisplayClock : NSObject
- (void)tick:(CADisplayLink *)link;
@end
@implementation InstarDisplayClock
- (void)tick:(CADisplayLink *)link {
    (void)link;
    signal_tick();
}
@end

#endif

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static CVReturn display_tick(CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *output,
                             CVOptionFlags in_flags, CVOptionFlags *out_flags, void *context) {
    (void)link; (void)now; (void)output; (void)in_flags; (void)out_flags; (void)context;
    if (atomic_load(&waiting_for_frame) && atomic_load(&work_pending)) {
        dispatch_async(dispatch_get_main_queue(), ^{ signal_tick(); });
    }
    return kCVReturnSuccess;
}

static void stop_display_clock(void) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
    [screen_link invalidate];
    [screen_link release];
    screen_link = nil;
#endif
    [paced_screen release];
    paced_screen = nil;
    if (fallback_link) {
        CVDisplayLinkStop(fallback_link);
        CVDisplayLinkRelease(fallback_link);
        fallback_link = NULL;
    }
}

static void update_display_clock(NSScreen *screen) {
    if (screen == paced_screen && (screen_link || fallback_link)) return;
    stop_display_clock();
    paced_screen = [screen retain];
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
    if (@available(macOS 14.0, *)) {
        InstarDisplayClock *clock = [[[InstarDisplayClock alloc] init] autorelease];
        screen_link = [[screen displayLinkWithTarget:clock selector:@selector(tick:)] retain];
        float rate = screen.maximumFramesPerSecond;
        if (rate > 0) screen_link.preferredFrameRateRange = CAFrameRateRangeMake(rate, rate, rate);
        [screen_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    }
#endif
    if (!screen_link && CVDisplayLinkCreateWithActiveCGDisplays(&fallback_link) == kCVReturnSuccess) {
        NSNumber *display = screen.deviceDescription[@"NSScreenNumber"];
        if (display) CVDisplayLinkSetCurrentCGDisplay(fallback_link, display.unsignedIntValue);
        CVDisplayLinkSetOutputCallback(fallback_link, display_tick, NULL);
        if (CVDisplayLinkStart(fallback_link) != kCVReturnSuccess) {
            CVDisplayLinkRelease(fallback_link);
            fallback_link = NULL;
        }
    }
}
#pragma clang diagnostic pop

void ui_wake_frame(void) {
    // Main-thread work is already part of this turn, but can queue a later turn.
    if (atomic_exchange(&wake_queued, true)) return;
    if (atomic_load(&waiting_for_frame)) {
        dispatch_async(dispatch_get_main_queue(), ^{ post_frame_event(FRAME_WAKE); });
    }
}

void ui_wait_frame(bool active, void (*yield_runtime)(void)) {
    if (![NSThread isMainThread] || !windows) return;
    @autoreleasepool {
        update_display_clock(NSApp.keyWindow.screen ?: windows->window.screen ?: NSScreen.mainScreen);
        atomic_store(&waiting_for_frame, true);
        bool queued = atomic_exchange(&wake_queued, false);
        atomic_store(&work_pending, active || queued);
        // A display link can stop when the display sleeps or disconnects.
        NSDate *deadline = nil;
        for (;;) {
            @autoreleasepool {
                // AppKit owns the main thread. Give its Instar worker a turn
                // even when no display tick or platform input is pending.
                yield_runtime();
                bool pending = atomic_load(&work_pending);
                if (pending && !deadline) {
                    double interval = screen_link || fallback_link ? 0.1 : 1.0 / 60;
                    deadline = [[NSDate alloc] initWithTimeIntervalSinceNow:interval];
                }
                NSDate *pulse = [NSDate dateWithTimeIntervalSinceNow:0.004];
                NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny
                    untilDate:pending ? [deadline earlierDate:pulse] : pulse inMode:NSDefaultRunLoopMode dequeue:YES];
                if (!event) {
                    if (pending && deadline.timeIntervalSinceNow <= 0) break;
                    continue;
                }
                if (frame_event(event, FRAME_TICK)) {
                    tick_queued = false;
                    if (pending) break;
                } else {
                    dispatch_event(event);
                    atomic_store(&work_pending, true);
                    atomic_exchange(&wake_queued, false);
                }
            }
        }
        [deadline release];
        atomic_store(&waiting_for_frame, false);
        atomic_store(&work_pending, false);
    }
}

bool ui_pump(void) {
    if (![NSThread isMainThread] || !selected || !selected->window) return false;
    @autoreleasepool {
        for (int i = 0; i < 64; i++) {
            NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate distantPast]
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
            if (!e) break;
            if (frame_event(e, FRAME_TICK)) tick_queued = false;
            dispatch_event(e);
        }
        [NSApp updateWindows];
        return !selected->delegate.closed && update_viewport();
    }
}

void ui_close(void) {
    if (![NSThread isMainThread] || !selected) return;
    @autoreleasepool {
        selected->window.delegate = nil;
        if (!selected->delegate.closed) [selected->window close];
        [selected->delegate release];
        [selected->view release];
        [selected->window release];
        renderer_release(selected->renderer);
        UiMetalWindow **link = &windows;
        while (*link != selected) link = &(*link)->next;
        *link = selected->next;
        free(selected);
        selected = NULL;
        if (!windows) stop_display_clock();
    }
}

bool ui_present(const UiDraw *draws, size_t count) {
    if (![NSThread isMainThread] || !selected || !selected->window) return false;
    if (!selected->visible || !selected->width || !selected->height) return true;
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [selected->layer nextDrawable];
        if (!drawable) return true;
        id<MTLCommandBuffer> commands = [selected->renderer.queue commandBuffer];
        if (!render(&selected->renderer, commands, drawable.texture, selected->scale, draws, count)) return false;
        uint64_t start = ui_render_metrics.enabled ? ui_frame_clock() : 0;
        [commands presentDrawable:drawable];
        [commands commit];
        if (start) ui_render_metrics.submit_ns = ui_frame_clock() - start;
        return true;
    }
}

void ui_clipboard(const char *value, size_t length) {
    if (![NSThread isMainThread]) return;
    @autoreleasepool {
        NSString *text = [[[NSString alloc] initWithBytes:value length:length encoding:NSUTF8StringEncoding] autorelease];
        if (text) {
            NSPasteboard *clipboard = [NSPasteboard generalPasteboard];
            [clipboard clearContents];
            [clipboard setString:text forType:NSPasteboardTypeString];
        }
    }
}

static NSCursor *cursor_for_style(int cursor) {
    switch (cursor) {
        case 2: return [NSCursor pointingHandCursor];
        case 3: return [NSCursor IBeamCursor];
        case 4: return [NSCursor crosshairCursor];
        default: break;
    }
    if (cursor >= 5 && cursor <= 8) {
        if (@available(macOS 15.0, *)) {
            static const NSCursorFrameResizePosition edges[] = {
                NSCursorFrameResizePositionLeft, NSCursorFrameResizePositionTop,
                NSCursorFrameResizePositionTopLeft, NSCursorFrameResizePositionTopRight,
            };
            return [NSCursor frameResizeCursorFromPosition:edges[cursor - 5] inDirections:NSCursorFrameResizeDirectionsAll];
        }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        if (cursor == 5) return [NSCursor resizeLeftRightCursor];
        if (cursor == 6) return [NSCursor resizeUpDownCursor];
#pragma clang diagnostic pop
        return [NSCursor crosshairCursor];
    }
    return [NSCursor arrowCursor];
}

void ui_cursor(int cursor) {
    if (!selected || !selected->window.isKeyWindow) return;
    NSCursor *style = cursor_for_style(cursor);
    if ([NSCursor currentCursor] != style) [style set];
}

char *ui_pasteboard(size_t *length) {
    @autoreleasepool {
        NSString *text = pasteboard_text();
        NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
        if (!data) return NULL;
        *length = data.length;
        char *copy = malloc(*length ? *length : 1);
        if (copy && *length) memcpy(copy, data.bytes, *length);
        return copy;
    }
}
