#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <math.h>
#include <simd/simd.h>

#include "ui.h"
#include "svg_render.h"
#include "shaders.h"

enum { ATLAS_SIZE = 2048 };

typedef struct {
    simd_float4 box, clip, fill, stroke, uv, flags;
} Instance;

typedef struct { int x, y, w, h, left, top; } Glyph;

typedef struct {
    NSMutableDictionary<NSString *, NSValue *> *glyphs;
    uint8_t *pixels;
    int x, y, row;
    float scale;
} Atlas;

typedef struct {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> pipeline;
} Renderer;

static void renderer_release(Renderer r) {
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
    return r->pipeline != nil;
}

static CTLineRef text_line(const char *value, size_t length, float size, int weight,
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
    if (atlas->y + height > ATLAS_SIZE) return false;
    if (!atlas->pixels) {
        atlas->pixels = calloc((size_t)ATLAS_SIZE, ATLAS_SIZE);
        if (!atlas->pixels) return false;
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
    atlas->x += width;
    if (height > atlas->row) atlas->row = height;
    return true;
}

static bool get_glyph(Atlas *atlas, CTFontRef font, NSString *name, CGGlyph id, Glyph *glyph) {
    NSString *key = [NSString stringWithFormat:@"%@/%g/%u", name, CTFontGetSize(font), (unsigned)id];
    NSValue *cached = atlas->glyphs[key];
    if (cached) {
        [cached getValue:glyph size:sizeof(*glyph)];
        return true;
    }
    *glyph = (Glyph){0};
    if (!raster_glyph(atlas, font, id, glyph)) return false;
    atlas->glyphs[key] = [NSValue value:glyph withObjCType:@encode(Glyph)];
    return true;
}

static simd_float4 vector_rect(UiRect r) { return (simd_float4){r.x, r.y, r.w, r.h}; }

static simd_float4 vector_color(uint32_t rgba) {
    UiColor c = ui_color(rgba);
    return (simd_float4){c.r, c.g, c.b, c.a};
}

static Instance shape(UiDraw d) {
    return (Instance){
        .box = vector_rect(d.box), .clip = vector_rect(d.clip),
        .fill = vector_color(d.fill), .stroke = vector_color(d.stroke),
        .flags = {d.kind, d.radius, d.border, d.blur},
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
    for (id object in runs) {
        CTRunRef run = (CTRunRef)object;
        CTFontRef font = CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
        NSString *name = [(NSString *)CTFontCopyPostScriptName(font) autorelease];
        CFIndex count = CTRunGetGlyphCount(run);
        for (CFIndex i = 0; i < count; i++) {
            CGGlyph id;
            CGPoint pos;
            CTRunGetGlyphs(run, CFRangeMake(i, 1), &id);
            CTRunGetPositions(run, CFRangeMake(i, 1), &pos);
            Glyph glyph;
            if (!get_glyph(atlas, font, name, id, &glyph)) { ok = false; break; }
            if (!glyph.w) continue;
            float scale = atlas->scale;
            float x = round((d.box.x + pos.x) * scale) / scale;
            float y = round((d.box.y - pos.y) * scale) / scale;
            Instance item = shape(d);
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

static const SvgBackend svg_backend = {svg_begin, svg_draw, svg_end};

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
    [texture replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:pixels bytesPerRow:w * 4];
    return texture;
}

static id<MTLTexture> asset_texture(id<MTLDevice> device, UiDraw d, float scale) {
    if (d.kind == UI_SVG || d.kind == UI_SVG_PATH) {
        SvgImage *svg = ui_svg_image(d, scale, &svg_backend);
        if (!svg) return nil;
        id<MTLTexture> texture = upload_texture(device, MTLPixelFormatBGRA8Unorm, ui_svg_width(svg),
                                                ui_svg_height(svg), ui_svg_pixels(svg));
        ui_svg_release(svg);
        return texture;
    }
    if (d.kind == UI_RGBA_IMAGE && d.size == UI_IMAGE_REPEAT) {
        int w, h;
        uint8_t *pixels = ui_decode_rgba(d, &w, &h);
        if (!pixels) return nil;
        id<MTLTexture> texture = upload_texture(device, MTLPixelFormatRGBA8Unorm, w, h, pixels);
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
    id<MTLTexture> texture = upload_texture(device, MTLPixelFormatRGBA8Unorm, w, h, CGBitmapContextGetData(ctx));
    CGContextRelease(ctx);
    return texture;
}

static void draw_instances(id<MTLRenderCommandEncoder> encoder, NSUInteger first, NSUInteger count) {
    if (count) {
        [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4
                  instanceCount:count baseInstance:first];
    }
}

static bool render(Renderer r, id<MTLCommandBuffer> commands, id<MTLTexture> target,
                   float scale, const UiDraw *draws, size_t count) {
    if (!commands || !target) return false;
    NSMutableData *instances = [NSMutableData data];
    NSMutableArray<NSNumber *> *asset_indices = [NSMutableArray array];
    NSMutableArray<id<MTLTexture>> *assets = [NSMutableArray array];
    NSMutableDictionary<NSString *, id<MTLTexture>> *textures = [NSMutableDictionary dictionary];
    Atlas atlas = {.glyphs = [NSMutableDictionary dictionary], .scale = scale};
    for (size_t i = 0; i < count; i++) {
        UiDraw d = draws[i];
        if (d.clip.w <= 0 || d.clip.h <= 0) continue;
        if (d.kind == UI_TEXT) {
            if (d.length && !text_instances(instances, &atlas, d)) {
                free(atlas.pixels);
                return false;
            }
        } else if (d.box.w > 0 && d.box.h > 0) {
            Instance item = shape(d);
            if (d.kind >= UI_SVG && d.kind <= UI_PATH) {
                NSString *source = [[[NSString alloc] initWithBytes:d.label length:d.length
                                                           encoding:NSUTF8StringEncoding] autorelease];
                if (!source.length) continue;
                NSString *key = d.kind == UI_PATH
                    ? [NSString stringWithFormat:@"%d:%g:%g:%g:%g:%g:%u:%@", d.kind, d.box.w, d.box.h,
                         d.box.x, d.box.y, d.border, d.fill, source]
                    : [NSString stringWithFormat:@"%d:%g:%g:%g:%g:%g:%u:%u:%@", d.kind, d.box.w, d.box.h,
                         d.size, d.kind <= UI_SVG_PATH ? 0.f : d.border, d.radius, d.fill, d.stroke, source];
                id<MTLTexture> texture = textures[key];
                if (!texture) {
                    texture = asset_texture(r.device, d, scale);
                    if (!texture) continue;
                    textures[key] = texture;
                }
                [asset_indices addObject:@(instances.length / sizeof(Instance))];
                [assets addObject:texture];
                item.uv = (simd_float4){0, 0, 1, 1};
                bool repeat = d.kind == UI_RGBA_IMAGE && d.size == UI_IMAGE_REPEAT;
                item.flags.y = d.kind == UI_PATH ? 0 : d.blur;
                item.flags.z = repeat || d.kind <= UI_SVG_PATH ? ui_asset_opacity(d) : 1;
                item.flags.w = repeat ? 1 : 0;
                if (repeat) item.uv = (simd_float4){0, 0, d.box.w / texture.width, d.box.h / texture.height};
            }
            [instances appendBytes:&item length:sizeof(item)];
        }
    }

    NSUInteger side = atlas.pixels ? ATLAS_SIZE : 1;
    MTLTextureDescriptor *mask = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                 width:side height:side mipmapped:NO];
    mask.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [r.device newTextureWithDescriptor:mask];
    uint8_t zero = 0;
    [texture replaceRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0
                  withBytes:atlas.pixels ? atlas.pixels : &zero bytesPerRow:side];
    free(atlas.pixels);

    NSUInteger bytes = instances.length;
    id<MTLBuffer> items = bytes ? [r.device newBufferWithBytes:instances.bytes length:bytes options:MTLResourceStorageModeShared] : nil;
    if (!texture || (bytes && !items)) {
        [items release];
        [texture release];
        return false;
    }

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (bytes) {
        simd_float3 screen = {(float)target.width / scale, (float)target.height / scale, scale};
        [encoder setRenderPipelineState:r.pipeline];
        [encoder setVertexBuffer:items offset:0 atIndex:0];
        [encoder setVertexBytes:&screen length:sizeof(screen) atIndex:1];
        [encoder setFragmentBuffer:items offset:0 atIndex:0];
        [encoder setFragmentBytes:&screen length:sizeof(screen) atIndex:1];
        [encoder setFragmentTexture:texture atIndex:0];
        [encoder setFragmentTexture:texture atIndex:1];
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
    [items release];
    [texture release];
    return encoder != nil;
}

bool ui_capture(const char *path, int width, int height, int scale, const UiDraw *draws, size_t count) {
    @autoreleasepool {
        Renderer r = {0};
        if (!renderer_init(&r, MTLPixelFormatRGBA8Unorm)) {
            renderer_release(r);
            return false;
        }
        NSUInteger w = (NSUInteger)width * scale, h = (NSUInteger)height * scale;
        NSUInteger stride = (w * 4 + 255) & ~(NSUInteger)255;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:w height:h mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> texture = [r.device newTextureWithDescriptor:desc];
        id<MTLBuffer> pixels = [r.device newBufferWithLength:stride * h options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> commands = [r.queue commandBuffer];
        bool ok = pixels && render(r, commands, texture, scale, draws, count);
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
                        if (p[3] && p[3] < 255) {
                            for (int c = 0; c < 3; c++) p[c] = (uint8_t)((p[c] * 255 + p[3] / 2) / p[3]);
                        }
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
@property(nonatomic) uint64_t actor;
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

static void post_modified_text(uint64_t pid, int kind, NSString *value, int flags) {
    NSData *data = [value dataUsingEncoding:NSUTF8StringEncoding];
    if (data) ui_post(pid, kind, 0, 0, flags, data.length ? data.bytes : "", data.length);
}

static void post_text(uint64_t pid, int kind, NSString *value) {
    post_modified_text(pid, kind, value, 0);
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
    ui_post(self.actor, kind, (int)floor(point.x), (int)floor(point.y), delta, "", 0);
}

- (void)flagsChanged:(NSEvent *)event {
    ui_post(self.actor, UI_MODIFIERS, 0, 0, modifiers(event), "", 0);
}
- (void)mouseMoved:(NSEvent *)event { [self postMouse:event kind:UI_POINTER delta:modifiers(event)]; }
- (void)mouseEntered:(NSEvent *)event { [self mouseMoved:event]; }
- (void)mouseExited:(NSEvent *)event {
    ui_post(self.actor, UI_LEAVE, 0, 0, modifiers(event), "", 0);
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
    double delta = event.scrollingDeltaY * (event.hasPreciseScrollingDeltas ? 1 : 24);
    int movement = (int)lround(-delta);
    double horizontal = event.scrollingDeltaX * (event.hasPreciseScrollingDeltas ? 1 : 24);
    int movementX = (int)lround(-horizontal);
    if (movement || movementX) ui_post(self.actor, UI_MODIFIERS, 0, 0, modifiers(event), "", 0);
    if (movement) [self postMouse:event kind:UI_WHEEL delta:movement];
    if (movementX) [self postMouse:event kind:UI_WHEEL_X delta:movementX];
}

- (BOOL)performKeyEquivalent:(NSEvent *)event {
    if (!(event.modifierFlags & NSEventModifierFlagCommand)) return NO;
    NSString *key = event.charactersIgnoringModifiers.lowercaseString;
    if ([key isEqualToString:@"v"]) {
        post_text(self.actor, UI_INSERT, [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString]);
    } else if ([key isEqualToString:@"c"]) {
        post_text(self.actor, UI_KEY, @"copy");
    } else if ([key isEqualToString:@"x"]) {
        post_text(self.actor, UI_KEY, @"cut");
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
        post_modified_text(self.actor, UI_KEY, key ?: value, flags);
    } else if (c >= 32 && (c < 0xf700 || c > 0xf8ff)) {
        post_modified_text(self.actor, UI_INSERT, value, flags);
    }
}
@end

@interface InstarWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic) BOOL closed;
@end
@implementation InstarWindowDelegate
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
    if (!ui_post(selected->view.actor, UI_RESIZE, width, height, (int)lroundf(scale * 1000), "", 0)) return false;
    selected->width = width;
    selected->height = height;
    selected->scale = scale;
    selected->visible = visible;
    return true;
}

bool ui_open(const char *title, int width, int height, uint64_t pid, int64_t id, bool unified_titlebar) {
    if (![NSThread isMainThread] || ui_select_window(id)) return false;
    selected = calloc(1, sizeof(*selected));
    if (!selected) return false;
    selected->id = id;
    selected->next = windows;
    windows = selected;
    @autoreleasepool {
        if (!renderer_init(&selected->renderer, MTLPixelFormatBGRA8Unorm)) {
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
        selected->view.actor = pid;
        selected->layer = [CAMetalLayer layer];
        selected->layer.device = selected->renderer.device;
        selected->layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        selected->layer.opaque = YES;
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

bool ui_pump(void) {
    if (![NSThread isMainThread] || !selected || !selected->window) return false;
    @autoreleasepool {
        for (int i = 0; i < 64; i++) {
            NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate distantPast]
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
            if (!e) break;
            NSView *view = e.window.contentView;
            if (e.type == NSEventTypeKeyDown && [view isKindOfClass:[InstarView class]] &&
                [(InstarView *)view performKeyEquivalent:e]) continue;
            [NSApp sendEvent:e];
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
    }
}

bool ui_present(const UiDraw *draws, size_t count) {
    if (![NSThread isMainThread] || !selected || !selected->window) return false;
    if (!selected->visible || !selected->width || !selected->height) return true;
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [selected->layer nextDrawable];
        if (!drawable) return true;
        id<MTLCommandBuffer> commands = [selected->renderer.queue commandBuffer];
        if (!render(selected->renderer, commands, drawable.texture, selected->scale, draws, count)) return false;
        [commands presentDrawable:drawable];
        [commands commit];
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
        NSString *text = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
        NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
        if (!data) return NULL;
        *length = data.length;
        char *copy = malloc(*length ? *length : 1);
        if (copy && *length) memcpy(copy, data.bytes, *length);
        return copy;
    }
}
