#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <math.h>
#include <simd/simd.h>

#include "ui.h"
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

static CTLineRef text_line(const char *value, size_t length, float size, int weight) {
    CFStringRef string = CFStringCreateWithBytes(NULL, (const UInt8 *)value, (CFIndex)length,
                                                  kCFStringEncodingUTF8, false);
    if (!string) return NULL;
    CTFontRef font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, NULL);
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

int64_t ui_measure_text(const char *value, size_t length, int size, int weight) {
    if (!length) return 0;
    CTLineRef line = text_line(value, length, size, weight);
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
    };
}

static bool text_instances(NSMutableData *data, Atlas *atlas, UiDraw d) {
    CTLineRef line = text_line(d.label, d.length, d.size, (int)d.border);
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

static id<MTLTexture> asset_texture(id<MTLDevice> device, UiDraw d, float scale) {
    NSData *data = nil;
    if (d.kind == UI_SVG) {
        data = [NSData dataWithBytes:d.label length:d.length];
    } else {
        char *path = ui_copy_path(d);
        if (!path) return nil;
        NSString *name = [NSString stringWithUTF8String:path];
        free(path);
        if (name) data = [NSData dataWithContentsOfFile:name];
    }
    if (!data.length) return nil;
    NSImage *image = [[[NSImage alloc] initWithData:data] autorelease];
    if (!image || image.size.width <= 0 || image.size.height <= 0) return nil;
    size_t w = (size_t)fmin(4096, ceil(d.box.w * scale));
    size_t h = (size_t)fmin(4096, ceil(d.box.h * scale));
    if (!w || !h) return nil;
    CGColorSpaceRef color = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(NULL, w, h, 8, w * 4, color, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(color);
    if (!ctx) return nil;
    NSGraphicsContext *graphics = [NSGraphicsContext graphicsContextWithCGContext:ctx flipped:NO];
    CGFloat ratio = fmin(w / image.size.width, h / image.size.height);
    NSSize size = NSMakeSize(image.size.width * ratio, image.size.height * ratio);
    [NSGraphicsContext saveGraphicsState];
    [NSGraphicsContext setCurrentContext:graphics];
    [image drawInRect:NSMakeRect((w - size.width) / 2, (h - size.height) / 2, size.width, size.height)
             fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
    [NSGraphicsContext restoreGraphicsState];
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    id<MTLTexture> texture = [[device newTextureWithDescriptor:desc] autorelease];
    [texture replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0
                  withBytes:CGBitmapContextGetData(ctx) bytesPerRow:w * 4];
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
            if (d.kind >= UI_SVG) {
                NSString *source = [[[NSString alloc] initWithBytes:d.label length:d.length
                                                           encoding:NSUTF8StringEncoding] autorelease];
                if (!source.length) continue;
                NSString *key = [NSString stringWithFormat:@"%d:%g:%g:%@", d.kind, d.box.w, d.box.h, source];
                id<MTLTexture> texture = textures[key];
                if (!texture) {
                    texture = asset_texture(r.device, d, scale);
                    if (!texture) continue;
                    textures[key] = texture;
                }
                [asset_indices addObject:@(instances.length / sizeof(Instance))];
                [assets addObject:texture];
                item.uv = (simd_float4){0, 0, 1, 1};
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
        (!!(flags & NSEventModifierFlagCommand) << 3);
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

- (void)mouseMoved:(NSEvent *)event { [self postMouse:event kind:UI_POINTER delta:modifiers(event)]; }
- (void)mouseEntered:(NSEvent *)event { [self mouseMoved:event]; }
- (void)mouseExited:(NSEvent *)event {
    (void)event;
    ui_post(self.actor, UI_LEAVE, 0, 0, 0, "", 0);
}
- (void)postButton:(NSEvent *)event kind:(int)kind {
    int flags = MIN(event.buttonNumber, 15) | (modifiers(event) << 4) | ((int)MIN(event.clickCount, 255) << 8);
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
    if (movement) [self postMouse:event kind:UI_WHEEL delta:movement];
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
static struct {
    NSWindow *window;
    InstarView *view;
    InstarWindowDelegate *delegate;
    CAMetalLayer *layer;
    Renderer renderer;
    float scale;
    int width, height;
    bool visible;
} window;

static bool update_viewport(void) {
    NSRect bounds = window.view.bounds;
    int width = (int)floor(bounds.size.width), height = (int)floor(bounds.size.height);
    float scale = (float)window.window.backingScaleFactor;
    bool visible = (window.window.occlusionState & NSWindowOcclusionStateVisible) != 0;
    if (width == window.width && height == window.height && scale == window.scale && visible == window.visible)
        return true;
    window.layer.contentsScale = scale;
    window.layer.drawableSize = CGSizeMake(width * scale, height * scale);
    if (!ui_post(window.view.actor, UI_RESIZE, width, height, 0, "", 0)) return false;
    window.width = width;
    window.height = height;
    window.scale = scale;
    window.visible = visible;
    return true;
}

bool ui_open(const char *title, int width, int height, uint64_t pid) {
    if (![NSThread isMainThread] || window.window) return false;
    @autoreleasepool {
        if (!renderer_init(&window.renderer, MTLPixelFormatBGRA8Unorm)) {
            renderer_release(window.renderer);
            memset(&window, 0, sizeof(window));
            return false;
        }
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        [app finishLaunching];

        NSRect frame = NSMakeRect(0, 0, width, height);
        window.window = [[NSWindow alloc] initWithContentRect:frame
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                      NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
              backing:NSBackingStoreBuffered defer:NO];
        window.window.releasedWhenClosed = NO;
        window.window.title = [NSString stringWithUTF8String:title];
        window.window.contentMinSize = NSMakeSize(420, 300);
        window.window.acceptsMouseMovedEvents = YES;
        window.delegate = [[InstarWindowDelegate alloc] init];
        window.window.delegate = window.delegate;
        window.view = [[InstarView alloc] initWithFrame:frame];
        window.view.actor = pid;
        window.layer = [CAMetalLayer layer];
        window.layer.device = window.renderer.device;
        window.layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        window.layer.opaque = YES;
        window.view.wantsLayer = YES;
        window.view.layer = window.layer;
        window.window.contentView = window.view;
        [window.window makeFirstResponder:window.view];
        [window.window center];
        [window.window makeKeyAndOrderFront:nil];
        [app activate];
        return update_viewport();
    }
}

void ui_configure(bool resizable, int min_width, int min_height) {
    if (!window.window) return;
    window.window.contentMinSize = NSMakeSize(min_width, min_height);
    if (!resizable) window.window.styleMask &= ~NSWindowStyleMaskResizable;
}

bool ui_pump(void) {
    if (![NSThread isMainThread] || !window.window) return false;
    @autoreleasepool {
        for (int i = 0; i < 64 && !window.delegate.closed; i++) {
            NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate distantPast]
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
            if (!e) break;
            if (e.type == NSEventTypeKeyDown && [window.view performKeyEquivalent:e]) continue;
            [NSApp sendEvent:e];
        }
        [NSApp updateWindows];
        return !window.delegate.closed && update_viewport();
    }
}

void ui_close(void) {
    if (![NSThread isMainThread] || !window.window) return;
    @autoreleasepool {
        window.window.delegate = nil;
        if (!window.delegate.closed) [window.window close];
        [window.delegate release];
        [window.view release];
        [window.window release];
        renderer_release(window.renderer);
        memset(&window, 0, sizeof(window));
    }
}

bool ui_present(const UiDraw *draws, size_t count) {
    if (![NSThread isMainThread] || !window.window) return false;
    if (!window.visible || !window.width || !window.height) return true;
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [window.layer nextDrawable];
        if (!drawable) return true;
        id<MTLCommandBuffer> commands = [window.renderer.queue commandBuffer];
        if (!render(window.renderer, commands, drawable.texture, window.scale, draws, count)) return false;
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

void ui_cursor(int cursor) {
    switch (cursor) {
        case 2: [[NSCursor pointingHandCursor] set]; break;
        case 3: [[NSCursor IBeamCursor] set]; break;
        case 4: [[NSCursor crosshairCursor] set]; break;
        default: [[NSCursor arrowCursor] set]; break;
    }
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
