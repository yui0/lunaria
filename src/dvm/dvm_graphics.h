/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Android Bitmap, Matrix and drawable rendering.
 * Implementation section of dvm_runtime.c; shared helpers remain in that
 * translation unit. Keep registration tables in dvm_runtime.c.
 */
/* ------------------------------------------------------------------------ *
 * android.graphics.Bitmap / BitmapFactory / BitmapDrawable
 * ------------------------------------------------------------------------ *
 * A Bitmap is its pixels: width x height ARGB_8888 words, decoded at
 * BitmapFactory time (stb_image, the decoder the overlay renderer links in).
 * getPixel/setPixel/createBitmap work on those words.  To be seen, a bitmap is
 * written out once as PNG under the emulator's cache and the view that shows
 * it names that file — the overlay draws from files. */


void dvm_graphics_finish(struct dvm *vm)
{
  luna_raster_jobs_destroy(vm->raster_jobs);
  vm->raster_jobs = NULL;
  vm->raster_jobs_initialized = false;
}

static void canvas_run_rows(struct dvm *vm, luna_raster_rows_fn rows,
                             void *context, const int limits[4], bool independent)
{
  if (limits[2] <= limits[0] || limits[3] <= limits[1]) return;
  size_t pixels = (size_t)(limits[2] - limits[0]) * (size_t)(limits[3] - limits[1]);
  if (!independent || pixels < 32768 || limits[3] - limits[1] < 16) {
    rows(context, limits[1], limits[3]);
    return;
  }
  if (!vm->raster_jobs_initialized) {
    unsigned total = (unsigned)luna_os_cpu_count();
    if (!total || total > 4) total = 4;
    const char *configured = getenv("LUNARIA_RASTER_THREADS");
    if (configured && *configured) {
      char *end;
      long value = strtol(configured, &end, 10);
      if (!*end && value >= 0) total = value < 1 ? 1 : value > 4 ? 4 : (unsigned)value;
    }
    vm->raster_jobs = luna_raster_jobs_create(total - 1);
    vm->raster_jobs_initialized = true;
  }
  luna_raster_jobs_run(vm->raster_jobs, rows, context, limits[1], limits[3]);
}

unsigned char *stbi_load_from_memory(const unsigned char *buf, int len,
                                     int *x, int *y, int *comp, int req);
void stbi_image_free(void *p);
void stbi_set_flip_vertically_on_load_thread(int flag);
int stbi_write_png(const char *path, int w, int h, int comp, const void *data,
                   int stride);
extern int stbi_write_png_compression_level, stbi_write_force_png_filter;
unsigned char *stbi_write_png_to_mem(const unsigned char *pixels, int stride,
                                     int x, int y, int n, int *out_len);

struct rt_bitmap {
  int32_t w, h;
  uint32_t *px;            /* ARGB, row-major */
  size_t *pixel_refs;      /* allocated when a display list shares these pixels */
  size_t allocation_bytes; /* original allocation when larger than the image */
  int32_t density;         /* DisplayMetrics density of the pixels */
  int config_index;
  dvm_ref color_space;
  bool recycled, is_mutable, has_alpha;
  bool unpremultiplied;    /* setPremultiplied(false) */
  unsigned gen, overlay_gen; /* the renderer's copy is current when they are equal */
  char overlay_key[64];
  struct lm_sink *native_sink;
  uint64_t native_serial;
  bool surface_frame;      /* the picture lives in the renderer; px[] is not kept current */
};

static size_t bitmap_pixel_bytes(const struct rt_bitmap *bm)
{
  return bm->config_index == 0 ? 1 : bm->config_index == 1 ? 2 :
         bm->config_index == 4 ? 8 : 4;
}

static size_t bitmap_allocation_bytes(const struct rt_bitmap *bm)
{
  return bm->allocation_bytes ? bm->allocation_bytes :
         (size_t)bm->w * bm->h * bitmap_pixel_bytes(bm);
}

static void bitmap_release_pixels(struct rt_bitmap *bitmap)
{
  if (!bitmap->pixel_refs || --*bitmap->pixel_refs == 0) {
    free(bitmap->px);
    free(bitmap->pixel_refs);
  }
  bitmap->px=NULL;
  bitmap->pixel_refs=NULL;
}

static void bitmap_destroy(void *data)
{
  struct rt_bitmap *bitmap = data;
  if (!bitmap) return;
  luna_overlay_image_forget(bitmap->overlay_key);
  lm_sink_free(bitmap->native_sink);
  bitmap_release_pixels(bitmap);
  free(bitmap);
}

static struct rt_bitmap *bitmap_of(struct dvm *vm, dvm_ref b)
{
  struct dvm_object *o = b ? dvm__obj(vm, b) : NULL;
  struct rt_bitmap *bm=o ? o->data : NULL;
  if(bm && !bm->recycled && bm->native_sink && lm_sink_snapshot_argb(bm->native_sink,&bm->native_serial,&bm->px,&bm->w,&bm->h)) {
    ++bm->gen;
    bm->overlay_gen=bm->gen;
  }
  return bm;
}

static bool surface_capture_refresh(struct dvm *vm,dvm_ref ref)
{
  struct dvm_object *obj=ref ? dvm__obj(vm,ref) : NULL;
  struct rt_bitmap *bm=obj ? obj->data : NULL;
  if (!bm || !bm->native_sink) return false;
  unsigned previous=bm->gen;
  (void)bitmap_of(vm,ref);
  return bm->gen!=previous;
}

/* The density of the screen the emulator presents: the same number
 * AConfiguration, DisplayMetrics and the property table report, so dp and px
 * mean one thing wherever an app asks. */
static int32_t device_density_dpi(void)
{
  const struct lunaria_screen *screen = lunaria_screen();
  return screen && screen->density > 0 ? screen->density : 160;
}

static dvm_ref bitmap_new(struct dvm *vm, int32_t w, int32_t h)
{
  if (w <= 0 || h <= 0 || (int64_t)w * h > (1 << 28)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException",
               "width and height must be > 0");
    return 0;
  }
  struct dvm_class *c = dvm__class_by_desc(vm, "Landroid/graphics/Bitmap;");
  dvm_ref b = c ? dvm_new_object(vm, c) : 0;
  struct dvm_object *o = b ? dvm__obj(vm, b) : NULL;
  if (!o) return 0;
  struct rt_bitmap *bm = calloc(1, sizeof *bm);
  uint32_t *px = calloc((size_t)w * (size_t)h, sizeof *px);
  if (!bm || !px) {
    free(bm);
    free(px);
    dvm__throw(vm, "java/lang/OutOfMemoryError", "Bitmap %dx%d", w, h);
    return 0;
  }
  bm->w = w;
  bm->h = h;
  bm->px = px;
  vm->heap_allocated += (uint64_t)w * (uint64_t)h * sizeof *px;
  bm->density = device_density_dpi();
  bm->has_alpha = true;
  bm->config_index = 3; /* ARGB_8888 */
  bm->gen = 1;
  o->data = bm;
  o->data_destroy = bitmap_destroy;
  return b;
}

/* The UI thread is the window BufferQueue consumer. lm_sink_take owns its
 * front buffer until this consumer takes another one, even with an async
 * decoder producer. Keep pixels in memory and reuse the Bitmap for each size. */
static void bitmap_assign_key(struct rt_bitmap *bm);
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
static void surface_image_release(void *sink) {
  lm_sink_free(sink);
}
static void surface_image_pull(void *sink,const char *key,int64_t present_ns)
{
  const uint8_t *rgba=NULL;
  int w=0,h=0;
  if(lm_sink_take_at(sink,present_ns,&rgba,&w,&h)) (void)luna_overlay_image_rgba(key,w,h,rgba);
}
static bool surface_refresh_bitmap_mode(struct dvm *vm, dvm_ref surface,bool direct)
{
  struct lm_sink *sink = surface_sink(vm, surface);
  dvm_ref existing=ui_obj(vm,surface,"bufferBitmap","Landroid/graphics/Bitmap;");
  struct dvm_object *existing_object=existing ? dvm__obj(vm,existing) : NULL;
  struct rt_bitmap *existing_bitmap=existing_object ? existing_object->data : NULL;
  if(direct && sink && existing_bitmap && existing_bitmap->native_sink==sink) return false;
  const uint8_t *rgba = NULL;
  int w = 0, h = 0;
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC,&now);
  int64_t present=(int64_t)now.tv_sec*1000000000+now.tv_nsec;
  if (!sink || !lm_sink_take_at(sink,present,&rgba,&w,&h)) return false;
  dvm_ref bitmap = ui_obj(vm, surface, "bufferBitmap", "Landroid/graphics/Bitmap;");
  struct rt_bitmap *bm = bitmap_of(vm, bitmap);
  if (!bm || bm->w != w || bm->h != h) {
    bitmap = bitmap_new(vm, w, h);
    if (!bitmap) return false;
    bm = bitmap_of(vm, bitmap);
    (void)(dvm_set_field)(vm, surface, "bufferBitmap", "Landroid/graphics/Bitmap;",
    (union dvm_value) {
      .l=bitmap
    });
  }
  /* The picture goes to the renderer as it came out of the decoder.  Turning a
   * 1080p frame into a Bitmap, drawing that scaled into the view's raster and
   * converting the raster again cost three passes over the frame, thirty times
   * a second, on the thread that runs the UI; the view's box scales it on the
   * GPU.  The Bitmap keeps its size (so the surface is still a drawing surface)
   * and its picture lives in the renderer under its own name. */
  if (!bm->overlay_key[0]) bitmap_assign_key(bm);
  const bool published = luna_overlay_image_rgba(bm->overlay_key, w, h, rgba);
  /* The Bitmap still holds the pixels, for anything that reads or draws it. */
  lm_rgba_to_argb(bm->px,rgba,(size_t)w*h);
  ++bm->gen;
  if (published) {
    bm->overlay_gen = bm->gen;
    bm->surface_frame = true;
    /* Ownership of subsequent acquisitions moves to the compositor. CPU
     * readers mirror its front lazily; a new video frame needs no traversal. */
    if (direct) {
      lm_sink_ref(sink);
      if(luna_overlay_image_source(bm->overlay_key,sink,surface_image_pull,surface_image_release)) {
        lm_sink_free(bm->native_sink);
        lm_sink_ref(sink);
        bm->native_sink=sink;
        (void)lm_sink_snapshot_argb(sink,&bm->native_serial,&bm->px,&bm->w,&bm->h);
      } else lm_sink_free(sink);
    }
  }
  return true;
}
static bool surface_refresh_bitmap(struct dvm *vm,dvm_ref surface)
{
  return surface_refresh_bitmap_mode(vm,surface,true);
}

static bool bitmap_live(struct dvm *vm, struct rt_bitmap *bm)
{
  if (bm && !bm->recycled) return true;
  dvm__throw(vm, "java/lang/IllegalStateException",
             "Can't call on a recycled bitmap");
  return false;
}

/* The bitmap as a PNG file the overlay can load; rewritten when the pixels
 * changed since last time. */
/* The renderer's name for a bitmap's picture.  One counter for every bitmap, so
 * two bitmaps never share a key and show each other's pixels. */
static void bitmap_assign_key(struct rt_bitmap *bm)
{
  static atomic_ullong sequence;
  snprintf(bm->overlay_key, sizeof bm->overlay_key, "lunaria-bitmap-%llu",
           atomic_fetch_add(&sequence, 1) + 1);
}

static const char *bitmap_png_path(struct dvm *vm, dvm_ref b)
{
  struct rt_bitmap *bm = bitmap_of(vm, b);
  if (!bm || bm->recycled || !bm->px) return NULL;
  bool fresh = !bm->overlay_key[0];
  if (fresh) bitmap_assign_key(bm);
  /* The pixels go to the renderer as they are: encoding them to a PNG file for
   * the renderer to decode again cost more than drawing the picture did. */
  if (fresh || bm->overlay_gen != bm->gen) {
    if (!luna_overlay_image_argb(bm->overlay_key, bm->w, bm->h, bm->px)) return NULL;
    bm->overlay_gen = bm->gen;
  }
  return bm->overlay_key;
}

/* Bilinear resample into a new bitmap (createScaledBitmap, density scaling). */
static dvm_ref bitmap_scaled(struct dvm *vm, struct rt_bitmap *src,
                             int32_t w, int32_t h, bool filter)
{
  dvm_ref r = bitmap_new(vm, w, h);
  struct rt_bitmap *dst = bitmap_of(vm, r);
  if (!dst) return 0;
  for (int32_t y = 0; y < h; ++y)
    for (int32_t x = 0; x < w; ++x) {
      const float fx = ((float)x + 0.5f) * (float)src->w / (float)w - 0.5f;
      const float fy = ((float)y + 0.5f) * (float)src->h / (float)h - 0.5f;
      if (!filter) {
        int32_t sx = (int32_t)((float)x * (float)src->w / (float)w);
        int32_t sy = (int32_t)((float)y * (float)src->h / (float)h);
        dst->px[(size_t)y * (size_t)w + (size_t)x] =
          src->px[(size_t)sy * (size_t)src->w + (size_t)sx];
        continue;
      }
      int32_t x0 = (int32_t)floorf(fx), y0 = (int32_t)floorf(fy);
      const float ax = fx - (float)x0, ay = fy - (float)y0;
      int32_t x1 = x0 + 1, y1 = y0 + 1;
      if (x0 < 0) x0 = 0;
      if (y0 < 0) y0 = 0;
      if (x1 >= src->w) x1 = src->w - 1;
      if (y1 >= src->h) y1 = src->h - 1;
      if (x0 >= src->w) x0 = src->w - 1;
      if (y0 >= src->h) y0 = src->h - 1;
      uint32_t out = 0;
      for (int ch = 0; ch < 32; ch += 8) {
        const float p00 = (float)((src->px[(size_t)y0 * src->w + x0] >> ch) & 0xff);
        const float p10 = (float)((src->px[(size_t)y0 * src->w + x1] >> ch) & 0xff);
        const float p01 = (float)((src->px[(size_t)y1 * src->w + x0] >> ch) & 0xff);
        const float p11 = (float)((src->px[(size_t)y1 * src->w + x1] >> ch) & 0xff);
        const float v = (p00 * (1 - ax) + p10 * ax) * (1 - ay) +
                        (p01 * (1 - ax) + p11 * ax) * ay;
        out |= (uint32_t)(v + 0.5f) << ch;
      }
      dst->px[(size_t)y * (size_t)w + (size_t)x] = out;
    }
  dst->density = src->density;
  return r;
}

static bool texture_view_get_bitmap(struct dvm *vm,dvm_ref self,
    const union dvm_value *args,int nargs,union dvm_value *out)
{
  dvm_ref target=nargs==1 ? ARG(0).l : 0;
  if (nargs==1 && !target) RETL(0);
  dvm_ref texture=ui_obj(vm,self,"surfaceTexture","Landroid/graphics/SurfaceTexture;");
  int width=nargs==2 ? ARG(0).i : view_span(vm,self,false);
  int height=nargs==2 ? ARG(1).i : view_span(vm,self,true);
  if (!texture || width<=0 || height<=0) RETL(target);
  if (target) {
    struct rt_bitmap *bm=bitmap_of(vm,target);
    if (!bm || bm->recycled || !bm->is_mutable) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","TextureView bitmap must be mutable and not recycled");
      return false;
    }
    width=bm->w;
    height=bm->h;
  } else {
    target=bitmap_new(vm,width,height);
    if (!target) return false;
    bitmap_of(vm,target)->is_mutable=true;
  }
  dvm_pin(vm,target);
  if (!texture_view_prepare(vm,self,true)) {
    dvm_unpin(vm,target);
    return false;
  }
  dvm_ref surface=ui_obj(vm,self,"textureSurface","Landroid/view/Surface;");
  dvm_ref source=ui_obj(vm,surface,"bufferBitmap","Landroid/graphics/Bitmap;");
  (void)surface_capture_refresh(vm,source);
  bool good=true;
  if (source) {
    dvm_ref canvas=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Canvas"));
    dvm_pin(vm,canvas);
    union dvm_value arg={.l=target},ignored={0};
    good=canvas && am_vcall(vm,canvas,"<init>","(Landroid/graphics/Bitmap;)V",&arg,1,&ignored);
    int vw=view_span(vm,self,false),vh=view_span(vm,self,true);
    union dvm_value scale[]={{.f=(float)width/vw},{.f=(float)height/vh}};
    if (good) good=am_vcall(vm,canvas,"scale","(FF)V",scale,2,&ignored);
    dvm_ref matrix=ui_obj(vm,self,"textureTransform","Landroid/graphics/Matrix;");
    arg.l=matrix;
    if (good && matrix) good=am_vcall(vm,canvas,"concat","(Landroid/graphics/Matrix;)V",&arg,1,&ignored);
    dvm_ref rect=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Rect"));
    rt_set_int(vm,rect,"right",vw);
    rt_set_int(vm,rect,"bottom",vh);
    union dvm_value draw[]={{.l=source},{0},{.l=rect},{0}};
    if (good) good=am_vcall(vm,canvas,"drawBitmap",
        "(Landroid/graphics/Bitmap;Landroid/graphics/Rect;Landroid/graphics/Rect;Landroid/graphics/Paint;)V",draw,4,&ignored);
    dvm_unpin(vm,canvas);
  }
  dvm_unpin(vm,target);
  if (!good) return false;
  RETL(target);
}

/* Dependency-free WebP support belongs to the BitmapFactory decoder. */
#include "thirdparty/cats_webp.h"

/* Canvas size and alpha from the RIFF headers, so bounds queries decode nothing. */
static bool bitmap_webp_probe(const uint8_t *d, size_t n, size_t *w, size_t *h, bool *alpha)
{
  if (n < 20 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WEBP", 4)) return false;
  bool found = false, has_alph = false, vp8x_alpha = false;
  for (size_t off = 12; off + 8 <= n;) {
    const uint8_t *c = d + off;
    size_t len = (size_t)c[4] | (size_t)c[5] << 8 | (size_t)c[6] << 16 | (size_t)c[7] << 24;
    const uint8_t *body = c + 8;
    size_t avail = n - off - 8;
    if (len > avail) len = avail;
    if (!memcmp(c, "VP8X", 4) && len >= 10) {
      vp8x_alpha = body[0] & 0x10;
      *w = 1u + (body[4] | body[5] << 8 | body[6] << 16);
      *h = 1u + (body[7] | body[8] << 8 | body[9] << 16);
      found = true;
    } else if (!memcmp(c, "ALPH", 4)) {
      has_alph = true;
    } else if (!memcmp(c, "VP8 ", 4) && len >= 10 && !found) {
      *w = (body[6] | body[7] << 8) & 0x3fff;
      *h = (body[8] | body[9] << 8) & 0x3fff;
      found = true;
    } else if (!memcmp(c, "VP8L", 4) && len >= 5 && body[0] == 0x2f && !found) {
      uint32_t bits = body[1] | body[2] << 8 | body[3] << 16 | (uint32_t)body[4] << 24;
      *w = (bits & 0x3fff) + 1u;
      *h = ((bits >> 14) & 0x3fff) + 1u;
      vp8x_alpha = bits >> 28 & 1;
      found = true;
    }
    off += 8 + len + (len & 1);
  }
  *alpha = vp8x_alpha || has_alph;
  return found && *w && *h;
}

static bool bitmap_decode_webp(const uint8_t *data, size_t length, bool bounds_only,
                               int *width, int *height, int *components, uint8_t **rgba)
{
  *rgba = NULL;
  if (!data || !length) return false;
  size_t w = 0, h = 0;
  bool alpha = false;
  if (!bitmap_webp_probe(data, length, &w, &h, &alpha) || w > (1u << 28) / h) return false;
  if (!bounds_only) {
    unsigned dw = 0, dh = 0;
    int has_alpha = 0;
    uint8_t *pixels = NULL;
    if (cats_webp_lossy_decode(data, length, &pixels, &dw, &dh, &has_alpha) != 0 || !pixels) {
      free(pixels);
      pixels = NULL;
      size_t bytes = 0;
      cats_webp_info info;
      if (cats_webp_decode(data, length, &pixels, &bytes, &info) != 0 || !pixels) {
        free(pixels);
        return false;
      }
      dw = info.width; dh = info.height;
    }
    if (dw != w || dh != h) { free(pixels); return false; }
    *rgba = pixels;
  }
  *width = (int)w;
  *height = (int)h;
  *components = alpha ? 4 : 3;
  return true;
}

bool dvm_image_webp_decode(const unsigned char *data, size_t size, int *w, int *h, unsigned char **rgba)
{
  int components;
  return bitmap_decode_webp(data, size, false, w, h, &components, rgba);
}

/* BitmapFactory.Options fields this decoder honours. */
static const struct rt_field rt_bitmap_options_fields[] = {
  { "inJustDecodeBounds", "Z" }, { "inSampleSize", "I" },
  { "inScaled", "Z" }, { "inDensity", "I" }, { "inTargetDensity", "I" },
  { "inMutable", "Z" }, { "inPreferredConfig", "Landroid/graphics/Bitmap$Config;" },
  { "inBitmap", "Landroid/graphics/Bitmap;" },
  { "outWidth", "I" }, { "outHeight", "I" },
  { "outMimeType", "Ljava/lang/String;" },
  F_END
};

static void bitmap_decode_reuse_error(struct dvm *vm)
{
  dvm__throw(vm,"java/lang/IllegalArgumentException","Problem decoding into existing bitmap");
}

static bool bitmap_options_init(struct dvm *vm, dvm_ref self,
                                const union dvm_value *args, int nargs,
                                union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  rt_set_int(vm, self, "inScaled", 1);   /* the documented default */
  RETV();
}

static const char *image_mime(const uint8_t *d, size_t n)
{
  if (n >= 8 && !memcmp(d, "\x89PNG", 4)) return "image/png";
  if (n >= 3 && d[0] == 0xff && d[1] == 0xd8) return "image/jpeg";
  if (n >= 6 && !memcmp(d, "GIF8", 4)) return "image/gif";
  if (n >= 2 && d[0] == 'B' && d[1] == 'M') return "image/bmp";
  if (n >= 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4))
    return "image/webp";
  return NULL;
}

/* PNG npTc stores Res_png_9patch integers in network order. The Java
 * byte[] uses native order, with offsets into its own serialized storage. */
static uint32_t bitmap_png_u32(const uint8_t *p)
{
  return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3];
}
static bool bitmap_png_ninepatch(struct dvm *vm,dvm_ref bitmap,const uint8_t *png,
                                 size_t length,int width,int height,int outw,int outh)
{
  if(length<8 || memcmp(png,"\x89PNG\r\n\x1a\n",8)) return true;
  for(size_t at=8;at<=length && length-at>=12;) {
    uint32_t n=bitmap_png_u32(png+at);
    if(n>length-at-12) return true;
    const uint8_t *chunk=png+at+8;
    if(!memcmp(png+at+4,"npTc",4)) {
      if(n<32) return true;
      unsigned nx=chunk[1],ny=chunk[2],colors=chunk[3];
      size_t size=32+4*(nx+ny+colors);
      if(!nx || !ny || (nx&1) || (ny&1) || n!=size) return true;
      /* Reject divisions outside the decoded bitmap before scaling them. */
      for(unsigned axis=0;axis<2;++axis) {
        unsigned count=axis ? ny : nx,offset=axis ? nx : 0;
        uint32_t previous=0,limit=axis ? height : width;
        for(unsigned i=0;i<count;++i) {
          uint32_t value=bitmap_png_u32(chunk+32+4*(offset+i));
          if(value>limit || (i && value<=previous)) return true;
          previous=value;
        }
      }
      dvm_pin(vm,bitmap);
      dvm_ref array=dvm_new_array(vm,'B',NULL,(uint32_t)size);
      dvm_unpin(vm,bitmap);
      if(!array) return false;
      uint8_t *native=dvm_array_data(vm,array);
      memcpy(native,chunk,size);
      native[0]=1;
      uint32_t offsets[]={32,32+4*nx,32+4*(nx+ny)};
      memcpy(native+4,&offsets[0],4);
      memcpy(native+8,&offsets[1],4);
      memcpy(native+28,&offsets[2],4);
      for(size_t i=12;i<size;i+=4) {
        if(i==28) continue;
        uint32_t value=bitmap_png_u32(chunk+i);
        if(i<28 && (int32_t)value>=0) {
          int source=i<20 ? width : height,target=i<20 ? outw : outh;
          value=(uint32_t)(((uint64_t)value*target+source/2)/source);
        } else if(i>=32 && i<32+4*(nx+ny)) {
          int source=i<32+4*nx ? width : height,target=i<32+4*nx ? outw : outh;
          value=(uint32_t)(((uint64_t)value*target+source/2)/source);
        }
        memcpy(native+i,&value,4);
      }
      (void)(dvm_set_field)(vm,bitmap,"ninePatchChunk","[B",(union dvm_value){.l=array});
      return true;
    }
    at+=(size_t)n+12;
  }
  return true;
}

/* Decodes encoded image bytes.  `src_density` is the density the bytes were
 * made for (0 when unknown / not a resource); with inScaled the result is
 * scaled to the target density, as decodeResource does.  Returns 0 with no
 * exception pending when the data cannot be decoded — BitmapFactory's
 * answer is null, not a throw. */
static dvm_ref bitmap_decode(struct dvm *vm, const uint8_t *data, size_t len,
                             dvm_ref opts, int32_t src_density)
{
  int w = 0, h = 0, comp = 0;
  const char *mime = image_mime(data, len);
  const bool webp = mime && !strcmp(mime, "image/webp");
  const bool bounds_only = opts && rt_get_int(vm, opts, "inJustDecodeBounds");
  union dvm_value reuse= {0};
  if(opts && !bounds_only) (dvm_get_field)(vm,opts,"inBitmap","Landroid/graphics/Bitmap;",&reuse);
  /* The stream decoder can release the interpreter lock. Keep the bitmap we
   * read from Options alive until this call returns. */
  dvm_pin(vm,reuse.l);
  stbi_set_flip_vertically_on_load_thread(0);
  uint8_t *rgba = NULL;
  bool decoded;
  /* Decompressing touches only host memory, and a poster takes tens of
   * milliseconds: do it without the interpreter lock so the main thread, which
   * is usually the one waiting for it, keeps running other work. */
  const unsigned gil_depth = dvm_gil_unlock_all(vm);
  if (webp) decoded = bitmap_decode_webp(data, len, bounds_only, &w, &h, &comp, &rgba);
  else {
    rgba = len <= INT_MAX ? stbi_load_from_memory(data, (int)len, &w, &h, &comp, 4) : NULL;
    decoded = rgba != NULL;
  }
  dvm_gil_relock(vm, gil_depth);
  if (!decoded) {
    static int told;
    if (told++ < 8)
      fprintf(stderr, "[bitmap] cannot decode %zu bytes (%s)\n", len,
              mime ? mime : "unknown format");
    if (opts) {
      rt_set_int(vm, opts, "outWidth", -1);
      rt_set_int(vm, opts, "outHeight", -1);
    }
    if(reuse.l) bitmap_decode_reuse_error(vm);
    goto failed;
  }
  int sample = opts ? rt_get_int(vm, opts, "inSampleSize") : 1;
  if (sample < 1) sample = 1;
  /* inSampleSize is rounded down to a power of two. */
  while (sample & (sample - 1)) sample &= sample - 1;
  int32_t ow = (w + sample - 1) / sample, oh = (h + sample - 1) / sample;
  int32_t target = 0;
  if (opts) {
    const bool scaled = rt_get_int(vm, opts, "inScaled") != 0;
    int32_t in_d = rt_get_int(vm, opts, "inDensity");
    target = rt_get_int(vm, opts, "inTargetDensity");
    if (!in_d) in_d = src_density;
    if (scaled && in_d > 0 && target > 0 && in_d != target) {
      ow = (int32_t)((float)ow * (float)target / (float)in_d + 0.5f);
      oh = (int32_t)((float)oh * (float)target / (float)in_d + 0.5f);
    } else {
      target = in_d;
    }
    rt_set_int(vm, opts, "outWidth", ow);
    rt_set_int(vm, opts, "outHeight", oh);
    union dvm_value m = { .l = mime ? dvm_new_string(vm, mime) : 0 };
    (void)(dvm_set_field)(vm, opts, "outMimeType", "Ljava/lang/String;", m);
    if (rt_get_int(vm, opts, "inJustDecodeBounds")) {
      if (webp) free(rgba);
      else stbi_image_free(rgba);
      goto failed;
    }
  } else if (src_density > 0 && src_density != device_density_dpi()) {
    target = device_density_dpi();
    ow = (int32_t)((float)ow * (float)target / (float)src_density + 0.5f);
    oh = (int32_t)((float)oh * (float)target / (float)src_density + 0.5f);
  }
  struct rt_bitmap *pooled=bitmap_of(vm,reuse.l);
  size_t allocation=pooled ? bitmap_allocation_bytes(pooled) : 0;
  size_t pixel_count=ow>0 && oh>0 ? (size_t)ow*oh : 0;
  if(reuse.l && (!pooled || pooled->recycled || !pooled->is_mutable ||
                 !pixel_count || pixel_count>allocation/sizeof(uint32_t))) {
    if(webp) free(rgba);
    else stbi_image_free(rgba);
    bitmap_decode_reuse_error(vm);
    goto failed;
  }
  dvm_ref full = bitmap_new(vm, w, h);
  struct rt_bitmap *bm = bitmap_of(vm, full);
  if (!bm) {
    if (webp) free(rgba);
    else stbi_image_free(rgba);
    goto failed;
  }
  for (size_t i = 0; i < (size_t)w * (size_t)h; ++i)
    bm->px[i] = (uint32_t)rgba[i * 4 + 3] << 24 |
                (uint32_t)rgba[i * 4 + 0] << 16 |
                (uint32_t)rgba[i * 4 + 1] << 8 | rgba[i * 4 + 2];
  bm->has_alpha = comp == 2 || comp == 4;
  if (webp) free(rgba);
  else stbi_image_free(rgba);
  bm->is_mutable = opts && rt_get_int(vm, opts, "inMutable");
  bool has_alpha=bm->has_alpha,mutable=bm->is_mutable;
  dvm_ref r=full;
  if(ow!=w || oh!=h) {
    dvm_pin(vm,full);
    r=bitmap_scaled(vm,bm,ow,oh,true);
    dvm_unpin(vm,full);
  }
  struct rt_bitmap *decoded_bitmap=bitmap_of(vm,r);
  if(!decoded_bitmap || !bitmap_png_ninepatch(vm,r,data,len,w,h,ow,oh)) goto failed;
  decoded_bitmap->has_alpha=has_alpha;
  decoded_bitmap->is_mutable=mutable;
  if(target>0) decoded_bitmap->density=target;
  if(pooled) {
    if((pooled->pixel_refs && *pooled->pixel_refs>1) || pixel_count>(size_t)pooled->w*pooled->h) {
      bitmap_release_pixels(pooled);
      pooled->px=decoded_bitmap->px;
      decoded_bitmap->px=NULL;
    } else {
      memcpy(pooled->px,decoded_bitmap->px,pixel_count*sizeof *pooled->px);
    }
    pooled->w=ow;
    pooled->h=oh;
    pooled->allocation_bytes=allocation;
    pooled->config_index=decoded_bitmap->config_index;
    pooled->color_space=decoded_bitmap->color_space;
    pooled->has_alpha=decoded_bitmap->has_alpha;
    pooled->unpremultiplied=decoded_bitmap->unpremultiplied;
    pooled->density=decoded_bitmap->density;
    ++pooled->gen;
    union dvm_value chunk= {0};
    (dvm_get_field)(vm,r,"ninePatchChunk","[B",&chunk);
    (dvm_set_field)(vm,reuse.l,"ninePatchChunk","[B",chunk);
    r=reuse.l;
  }
  dvm_unpin(vm,reuse.l);
  return r;
failed:
  dvm_unpin(vm,reuse.l);
  return 0;
}

/* Everything left in an InputStream, through its own read([BII)I. */
static uint8_t *stream_slurp(struct dvm *vm, dvm_ref stream, size_t *len)
{
  *len = 0;
  struct dvm_class *c = stream ? dvm_object_class(vm, stream) : NULL;
  struct dvm_method *rd = c ? dvm_find_method(vm, c, "read", "([BII)I") : NULL;
  if (!rd) return NULL;
  dvm_ref chunk = dvm_new_array(vm, 'B', "B", 16384);
  if (!chunk) return NULL;
  dvm_pin(vm, chunk);
  uint8_t *buf = NULL;
  size_t cap = 0;
  for (;;) {
    union dvm_value a[3] = { { .l = chunk }, { .i = 0 }, { .i = 16384 } }, r;
    if (!dvm_call(vm, rd, stream, a, 3, &r)) {
      free(buf);
      buf = NULL;
      break;
    }
    if (r.i < 0) break;
    if (!r.i) continue;
    if (*len + (size_t)r.i > cap) {
      cap = (cap ? cap * 2 : 65536);
      while (cap < *len + (size_t)r.i) cap *= 2;
      uint8_t *nb = realloc(buf, cap);
      if (!nb) {
        free(buf);
        buf = NULL;
        break;
      }
      buf = nb;
    }
    memcpy(buf + *len, dvm_array_data(vm, chunk), (size_t)r.i);
    *len += (size_t)r.i;
  }
  dvm_unpin(vm, chunk);
  return buf;
}

static bool bf_decodeStream(struct dvm *vm, dvm_ref self,
                            const union dvm_value *args, int nargs,
                            union dvm_value *out)
{
  (void)self;
  if (!ARG(0).l) RETL(0);
  size_t len = 0;
  uint8_t *data = stream_slurp(vm, ARG(0).l, &len);
  if (!data) {
    if (dvm_exception(vm)) return false;
    RETL(0);
  }
  dvm_ref opts = nargs >= 3 ? ARG(2).l : 0;
  dvm_ref r = bitmap_decode(vm, data, len, opts, 0);
  free(data);
  if (dvm_exception(vm)) return false;
  RETL(r);
}

/* Drawable.createFromResourceStream uses the stream's encoded image, not the
 * source name as a file path.  AssetManager streams can come from any APK
 * split and have no corresponding host file.  Decode through the same Bitmap
 * path used by BitmapFactory, then keep that Bitmap in a BitmapDrawable so
 * ImageView and View backgrounds see the same pixels. */
static bool drawable_create_from_resource_stream(struct dvm *vm, dvm_ref self,
    const union dvm_value *args,
    int nargs,
    union dvm_value *out)
{
  (void)self;
  if (nargs < 3 || !ARG(2).l) RETL(0);
  size_t len = 0;
  uint8_t *data = stream_slurp(vm, ARG(2).l, &len);
  if (!data) {
    if (dvm__env("LUNARIA_TRACE_DRAWABLE"))
      fprintf(stderr, "[drawable] stream read failed (exception=%d)\n",
              dvm_exception(vm) != 0);
    if (dvm_exception(vm)) return false;
    RETL(0);
  }
  dvm_ref bitmap = bitmap_decode(vm, data, len, 0, 0);
  free(data);
  if (dvm_exception(vm)) return false;
  if (dvm__env("LUNARIA_TRACE_DRAWABLE")) {
    const char *name = nargs > 3 && ARG(3).l ?
                       dvm_string_utf8(vm, ARG(3).l) : NULL;
    fprintf(stderr, "[drawable] stream %s: %zu bytes, bitmap=%u\n",
            name ? name : "(unnamed)", len, (unsigned)bitmap);
  }
  if (!bitmap) RETL(0);
  dvm_pin(vm, bitmap);
  struct dvm_class *klass =
    dvm__class_by_desc(vm, "Landroid/graphics/drawable/BitmapDrawable;");
  dvm_ref drawable = klass ? dvm_new_object(vm, klass) : 0;
  if (drawable) {
    union dvm_value value = { .l = bitmap };
    (void)(dvm_set_field)(vm, drawable, "bitmap", "Landroid/graphics/Bitmap;",
                        value);
  }
  dvm_unpin(vm, bitmap);
  RETL(drawable);
}

static bool bf_decodeByteArray(struct dvm *vm, dvm_ref self,
                               const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  (void)self;
  struct dvm_object *a = ARG(0).l ? dvm__obj(vm, ARG(0).l) : NULL;
  if (!a || a->kind != DVM_OBJ_ARRAY) {
    dvm__throw(vm, "java/lang/NullPointerException", "data");
    return false;
  }
  const int32_t off = ARG(1).i, len = ARG(2).i;
  if (off < 0 || len < 0 || (uint32_t)off + (uint32_t)len > a->length) {
    dvm__throw(vm, "java/lang/ArrayIndexOutOfBoundsException",
               "decodeByteArray");
    return false;
  }
  uint8_t *copy = malloc(len ? (size_t)len : 1);
  if (!copy) RETL(0);
  memcpy(copy, (const uint8_t *)a->data + off, (size_t)len);
  dvm_ref r = bitmap_decode(vm, copy, (size_t)len, nargs >= 4 ? ARG(3).l : 0, 0);
  free(copy);
  if (dvm_exception(vm)) return false;
  RETL(r);
}

static uint8_t *read_host_file(const char *path, size_t *len)
{
  *len = 0;
  FILE *f = luna_file_fopen(path, "rb");
  if (!f) return NULL;
  uint8_t *buf = NULL;
  size_t cap = 0;
  for (;;) {
    if (*len == cap) {
      cap = cap ? cap * 2 : 65536;
      uint8_t *nb = realloc(buf, cap);
      if (!nb) {
        free(buf);
        fclose(f);
        return NULL;
      }
      buf = nb;
    }
    size_t n = fread(buf + *len, 1, cap - *len, f);
    if (!n) break;
    *len += n;
  }
  fclose(f);
  return buf;
}

static bool bf_decodeFile(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)self;
  const char *p = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  if (!p) RETL(0);
  char host[DVM_PATH_MAX];
  const char *hp = arm_exec_map_guest_path(p, host, sizeof host);
  size_t len = 0;
  uint8_t *data = hp ? read_host_file(hp, &len) : NULL;
  if (!data) RETL(0);
  dvm_ref r = bitmap_decode(vm, data, len, nargs >= 2 ? ARG(1).l : 0, 0);
  free(data);
  if (dvm_exception(vm)) return false;
  RETL(r);
}

/* The density bucket a resource file came from, by its directory. */
static int32_t resource_density(const char *path)
{
  static const struct {
    const char *q;
    int d;
  } b[] = {
    { "-xxxhdpi", 640 }, { "-xxhdpi", 480 }, { "-xhdpi", 320 },
    { "-hdpi", 240 }, { "-tvdpi", 213 }, { "-mdpi", 160 }, { "-ldpi", 120 },
  };
  if (strstr(path, "-nodpi") || strstr(path, "-anydpi")) return 0;
  for (size_t i = 0; i < sizeof b / sizeof b[0]; ++i)
    if (strstr(path, b[i].q)) return b[i].d;
  return 160;   /* the unqualified directory is mdpi */
}

static const char *ui_drawable_path(int32_t res_id);

static bool bf_decodeResource(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)self;
  const char *path = ui_drawable_path(ARG(1).i);
  size_t len = 0;
  uint8_t *data = path ? read_host_file(path, &len) : NULL;
  if (!data) RETL(0);
  int32_t density = arm_exec_apk_resource_density(ARG(1).i);
  if (density <= 0) density = resource_density(path);
  dvm_ref r = bitmap_decode(vm, data, len, nargs >= 3 ? ARG(2).l : 0,
                            density);
  free(data);
  if (dvm_exception(vm)) return false;
  RETL(r);
}

static const struct rt_method rt_bitmap_factory[] = {
  SM("decodeStream", "(Ljava/io/InputStream;)Landroid/graphics/Bitmap;",
  bf_decodeStream),
  SM("decodeStream",
  "(Ljava/io/InputStream;Landroid/graphics/Rect;Landroid/graphics/BitmapFactory$Options;)Landroid/graphics/Bitmap;",
  bf_decodeStream),
  SM("decodeByteArray", "([BII)Landroid/graphics/Bitmap;", bf_decodeByteArray),
  SM("decodeByteArray",
  "([BIILandroid/graphics/BitmapFactory$Options;)Landroid/graphics/Bitmap;",
  bf_decodeByteArray),
  SM("decodeFile", "(Ljava/lang/String;)Landroid/graphics/Bitmap;",
  bf_decodeFile),
  SM("decodeFile",
  "(Ljava/lang/String;Landroid/graphics/BitmapFactory$Options;)Landroid/graphics/Bitmap;",
  bf_decodeFile),
  SM("decodeResource",
  "(Landroid/content/res/Resources;I)Landroid/graphics/Bitmap;",
  bf_decodeResource),
  SM("decodeResource",
  "(Landroid/content/res/Resources;ILandroid/graphics/BitmapFactory$Options;)Landroid/graphics/Bitmap;",
  bf_decodeResource),
  M_END,
};

static const struct rt_method rt_bitmap_options[] = {
  M("<init>", "()V", bitmap_options_init),
  M_END,
};

/* --- Bitmap methods ------------------------------------------------------ */

static bool bm_getWidth(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  RETI(bm ? bm->w : 0);
}

static bool bm_getHeight(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  RETI(bm ? bm->h : 0);
}

static bool bm_getByteCount(struct dvm *vm, dvm_ref self,
                            const union dvm_value *args, int nargs,
                            union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (builtin_is("getRowBytes")) RETI(bm ? bm->w * bitmap_pixel_bytes(bm) : 0);
  if (builtin_is("getAllocationByteCount")) RETI(bm && !bm->recycled ? bitmap_allocation_bytes(bm) : 0);
  RETI(bm && !bm->recycled ? bm->w * bm->h * bitmap_pixel_bytes(bm) : 0);
}

/* Encode a unit-range colour component as binary16, rounding ties to even.
 * The bitmap's CPU colour storage is unpremultiplied ARGB; Android's buffer
 * API exposes native pixel storage, which is premultiplied RGBA on ARM. */
static uint16_t bitmap_half(float value)
{
  uint32_t bits;
  memcpy(&bits, &value, sizeof bits);
  int exponent = (int)(bits >> 23) - 127 + 15;
  uint32_t mantissa = bits & 0x7fffffu;
  if (exponent <= 0) {
    if (exponent < -10) return 0;
    mantissa |= 0x800000u;
    unsigned shift = (unsigned)(14 - exponent);
    uint32_t rounded = mantissa >> shift;
    uint32_t rest = mantissa & ((1u << shift) - 1);
    uint32_t halfway = 1u << (shift - 1);
    return (uint16_t)(rounded + (rest > halfway || (rest == halfway && (rounded & 1))));
  }
  uint32_t rounded = ((uint32_t)exponent << 10) | (mantissa >> 13);
  uint32_t rest = mantissa & 8191;
  return (uint16_t)(rounded + (rest > 4096 || (rest == 4096 && (rounded & 1))));
}

static void bitmap_write_native(const struct rt_bitmap *bm, uint8_t *dst)
{
  const size_t width = bitmap_pixel_bytes(bm);
  for (size_t i = 0; i < (size_t)bm->w * bm->h; ++i, dst += width) {
    uint32_t color = bm->px[i];
    unsigned a = bm->has_alpha ? color >> 24 : 255;
    unsigned r = (color >> 16) & 255, g = (color >> 8) & 255, b = color & 255;
    if (bm->config_index == 0) {
      dst[0] = (uint8_t)a;
      continue;
    }
    if (bm->config_index == 1) {
      uint16_t packed = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
      dst[0] = (uint8_t)packed;
      dst[1] = (uint8_t)(packed >> 8);
    } else if (bm->config_index == 4) {
      float alpha = bm->unpremultiplied ? 1.0f : (float)a / 255.0f;
      uint16_t half[4] = { bitmap_half((float)r / 255.0f * alpha),
                           bitmap_half((float)g / 255.0f * alpha),
                           bitmap_half((float)b / 255.0f * alpha), bitmap_half((float)a / 255.0f)
                         };
      for (int c = 0; c < 4; ++c) {
        dst[c*2] = (uint8_t)half[c];
        dst[c*2+1] = (uint8_t)(half[c] >> 8);
      }
    } else {
      const unsigned component_alpha = bm->unpremultiplied ? 255 : a;
      dst[0] = (uint8_t)((r*component_alpha + 127) / 255);
      dst[1] = (uint8_t)((g*component_alpha + 127) / 255);
      dst[2] = (uint8_t)((b*component_alpha + 127) / 255);
      dst[3] = (uint8_t)a;
    }
  }
}

static bool bm_copyPixelsToBuffer(struct dvm *vm, dvm_ref self,
                                  const union dvm_value *args, int nargs,
                                  union dvm_value *out)
{
  (void)nargs;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (!bitmap_live(vm, bm)) return false;
  if (bm->config_index == 5) {
    dvm__throw(vm, "java/lang/IllegalStateException", "Hardware bitmap pixel access");
    return false;
  }
  dvm_ref buffer = ARG(0).l;
  if (!buffer) {
    dvm__throw(vm, "java/lang/NullPointerException", "buffer");
    return false;
  }
  struct dvm_class *cls = dvm_object_class(vm, buffer);
  if (!dvm__class_assignable(vm, cls, dvm_find_class(vm, "java/nio/ByteBuffer"))) {
    dvm__throw(vm, "java/lang/RuntimeException", "unsupported Buffer subclass");
    return false;
  }
  uint8_t *data = NULL;
  int32_t pos = 0, remaining = 0;
  size_t pixels = (size_t)bm->w * bm->h, width = bitmap_pixel_bytes(bm);
  if (!chan_buffer_window(vm, buffer, &data, &pos, &remaining) ||
      (size_t)remaining < pixels * width) {
    dvm__throw(vm, "java/lang/RuntimeException", "Buffer not large enough for pixels");
    return false;
  }
  if (!bb_writable(vm, buffer)) return false;
  bitmap_write_native(bm, data + pos);
  stream_set_field(vm, buffer, "pos", pos + (int32_t)(pixels * width));
  RETV();
}

static bool bm_getPixel(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)nargs;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (!bitmap_live(vm, bm)) return false;
  const int32_t x = ARG(0).i, y = ARG(1).i;
  if (x < 0 || y < 0 || x >= bm->w || y >= bm->h) {
    dvm__throw(vm, "java/lang/IllegalArgumentException",
               "x/y must be inside the bitmap");
    return false;
  }
  RETI((int32_t)bm->px[(size_t)y * bm->w + x]);
}

static bool bm_setPixel(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)nargs;
  (void)out;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (!bitmap_live(vm, bm)) return false;
  if (!bm->is_mutable) {
    dvm__throw(vm, "java/lang/IllegalStateException", "Bitmap is immutable");
    return false;
  }
  const int32_t x = ARG(0).i, y = ARG(1).i;
  if (x < 0 || y < 0 || x >= bm->w || y >= bm->h) {
    dvm__throw(vm, "java/lang/IllegalArgumentException",
               "x/y must be inside the bitmap");
    return false;
  }
  bm->px[(size_t)y * bm->w + x] = ARG(2).u;
  ++bm->gen;
  RETV();
}

/* getPixels / setPixels(int[] pixels, int offset, int stride, x, y, w, h). */
static bool bm_pixels(struct dvm *vm, dvm_ref self,
                      const union dvm_value *args, int nargs,
                      union dvm_value *out)
{
  (void)nargs;
  (void)out;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (!bitmap_live(vm, bm)) return false;
  const bool set = builtin_is("setPixels");
  if (set && !bm->is_mutable) {
    dvm__throw(vm, "java/lang/IllegalStateException", "Bitmap is immutable");
    return false;
  }
  struct dvm_object *a = ARG(0).l ? dvm__obj(vm, ARG(0).l) : NULL;
  const int32_t off = ARG(1).i, stride = ARG(2).i;
  const int32_t x = ARG(3).i, y = ARG(4).i, w = ARG(5).i, h = ARG(6).i;
  if (!a || x < 0 || y < 0 || w < 0 || h < 0 || x + w > bm->w ||
      y + h > bm->h || abs(stride) < w) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "bad region");
    return false;
  }
  int32_t *arr = a->data;
  for (int32_t r = 0; r < h; ++r) {
    const int64_t base = (int64_t)off + (int64_t)r * stride;
    if (base < 0 || base + w > (int64_t)a->length) {
      dvm__throw(vm, "java/lang/ArrayIndexOutOfBoundsException", "pixels");
      return false;
    }
    for (int32_t c = 0; c < w; ++c) {
      uint32_t *p = &bm->px[(size_t)(y + r) * bm->w + (size_t)(x + c)];
      if (set) *p = (uint32_t)arr[base + c];
      else arr[base + c] = (int32_t)*p;
    }
  }
  if (set) ++bm->gen;
  RETV();
}

static bool bm_eraseColor(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)nargs;
  (void)out;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (!bitmap_live(vm, bm)) return false;
  if (!bm->is_mutable) {
    dvm__throw(vm, "java/lang/IllegalStateException", "Bitmap is immutable");
    return false;
  }
  for (size_t i = 0; i < (size_t)bm->w * bm->h; ++i) bm->px[i] = ARG(0).u;
  ++bm->gen;
  RETV();
}

static bool bm_recycle(struct dvm *vm, dvm_ref self,
                       const union dvm_value *args, int nargs,
                       union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (bm && !bm->recycled) {
    bm->recycled = true;
    luna_overlay_image_forget(bm->overlay_key);
    bm->overlay_key[0]=0;
    bitmap_release_pixels(bm);
  }
  RETV();
}

static bool bm_flag(struct dvm *vm, dvm_ref self,
                    const union dvm_value *args, int nargs,
                    union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  const char *n = builtin_name(vm);
  if (dvm_streq(n,"isRecycled")) RETI(!bm || bm->recycled);
  if (dvm_streq(n,"isMutable")) RETI(bm && bm->is_mutable);
  if (dvm_streq(n,"hasAlpha")) RETI(bm && bm->has_alpha);
  if (dvm_streq(n,"getDensity")) RETI(bm ? bm->density : 0);
  RETI(0);
}

static bool bm_setDensity(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)nargs;
  (void)out;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (bm) bm->density = ARG(0).i;
  RETV();
}

static bool bm_setHasAlpha(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs,
                           union dvm_value *out)
{
  (void)nargs;
  (void)out;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (bm) bm->has_alpha = ARG(0).i != 0;
  RETV();
}

/* Bitmap.reconfigure(): the same pixel storage under new dimensions and
 * config, which is how a bitmap pool reuses one allocation for a smaller
 * image.  Only a mutable bitmap may be reshaped.  The raster here is always
 * 32-bit, so a request for more pixels than are held grows it, where a device
 * would refuse; whatever lies beyond the old contents is cleared. */
static bool bm_reconfigure(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs,
                           union dvm_value *out)
{
  (void)nargs;
  (void)out;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (!bitmap_live(vm, bm)) return false;
  const int32_t width = ARG(0).i, height = ARG(1).i;
  if (width <= 0 || height <= 0) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "width and height must be > 0");
    return false;
  }
  if (!ARG(2).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "config");
    return false;
  }
  if (!bm->is_mutable) {
    dvm__throw(vm, "java/lang/IllegalStateException", "Immutable bitmap passed to reconfigure");
    return false;
  }
  union dvm_value ordinal = { 0 };
  (void)(dvm_get_field)(vm, ARG(2).l, "ordinal", "I", &ordinal);
  if (ordinal.i < 0 || ordinal.i > 4) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Unknown Bitmap config");
    return false;
  }
  const size_t have = (size_t)bm->w * bm->h, want = (size_t)width * height;
  size_t allocation=bitmap_allocation_bytes(bm);
  if (want > have) {
    bool shared=bm->pixel_refs && *bm->pixel_refs>1;
    uint32_t *grown=shared ? malloc(want*sizeof *grown) : realloc(bm->px,want*sizeof *grown);
    if (!grown) {
      dvm__throw(vm, "java/lang/OutOfMemoryError", "Bitmap.reconfigure");
      return false;
    }
    if (shared) {
      memcpy(grown,bm->px,have*sizeof *grown);
      bitmap_release_pixels(bm);
    }
    memset(grown + have, 0, (want - have) * sizeof *grown);
    bm->px = grown;
  }
  bm->w = width;
  bm->h = height;
  bm->config_index = ordinal.i == 2 ? 3 : ordinal.i;   /* ARGB_4444 is upgraded by Android. */
  size_t bytes=want*bitmap_pixel_bytes(bm);
  bm->allocation_bytes=allocation>=bytes ? allocation : bytes;
  if (ordinal.i == 1) bm->has_alpha = false;
  ++bm->gen;
  RETV();
}

/* The raster holds straight (un-premultiplied) alpha whatever this says, so
 * the flag is state the app can read back rather than a change to the pixels;
 * Glide sets it on a pooled bitmap before decoding into it. */
static bool bm_setPremultiplied(struct dvm *vm, dvm_ref self,
                                const union dvm_value *args, int nargs,
                                union dvm_value *out)
{
  (void)nargs;
  (void)out;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (!bitmap_live(vm, bm)) return false;
  bm->unpremultiplied = ARG(0).i == 0;
  RETV();
}

static bool bm_isPremultiplied(struct dvm *vm, dvm_ref self,
                               const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (!bitmap_live(vm, bm)) return false;
  RETI(bm->has_alpha && !bm->unpremultiplied);
}

/* Public configuration metadata is independent of the host raster storage. */
static bool bm_getConfig(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_bitmap *bitmap=bitmap_of(vm,self);
  if(!bitmap_live(vm,bitmap)) return false;
  const char *names[]= {"ALPHA_8","RGB_565","ARGB_4444","ARGB_8888","RGBA_F16","HARDWARE","RGBA_1010102"};
  struct dvm_class *c = dvm__class_by_desc(vm, "Landroid/graphics/Bitmap$Config;");
  for (int i = 0; c && i < c->nsfields; ++i)
    if (!strcmp(c->sfields[i].name, names[bitmap->config_index])) RETL(c->sslots[i].l);
  RETL(0);
}

static bool bm_getColorSpace(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_bitmap *bitmap=bitmap_of(vm,self);
  if(!bitmap_live(vm,bitmap)) return false;
  RETL(bitmap->config_index==0 ? 0 : bitmap->color_space ? bitmap->color_space : color_space_named(vm,0));
}

/* --- android.graphics.Matrix --------------------------------------------- */

/* A 3x3 matrix, row-major as getValues() reports it: MSCALE_X, MSKEW_X,
 * MTRANS_X, MSKEW_Y, MSCALE_Y, MTRANS_Y, MPERSP_0..2.  pre* multiplies on the
 * right (M = M x T), post* on the left (M = T x M), as Skia defines them. */
static const struct rt_field rt_matrix_fields[] = {
  { "values", "[F" }, F_END
};

static float *matrix_values(struct dvm *vm, dvm_ref m)
{
  union dvm_value v = { 0 };
  if (!m) return NULL;
  (void)(dvm_get_field)(vm, m, "values", "[F", &v);
  if (!v.l) {
    v.l = dvm_new_array(vm, 'F', "F", 9);
    if (!v.l) return NULL;
    float *f = dvm_array_data(vm, v.l);
    f[0] = f[4] = f[8] = 1.0f;
    (void)(dvm_set_field)(vm, m, "values", "[F", v);
  }
  return dvm_array_data(vm, v.l);
}

static void mat_identity(float out[9])
{
  static const float identity[9]= {1,0,0,0,1,0,0,0,1};
  memcpy(out,identity,sizeof identity);
}
static void mat_mul(float out[9], const float a[9], const float b[9])
{
  float r[9];
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j)
      r[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] +
                     a[i * 3 + 2] * b[6 + j];
  memcpy(out, r, sizeof r);
}

static bool mat_invert(const float m[9], float out[9])
{
  const float det = m[0] * (m[4] * m[8] - m[5] * m[7]) -
                    m[1] * (m[3] * m[8] - m[5] * m[6]) +
                    m[2] * (m[3] * m[7] - m[4] * m[6]);
  if (fabsf(det) < 1e-12f) return false;
  const float id = 1.0f / det;
  out[0] = (m[4] * m[8] - m[5] * m[7]) * id;
  out[1] = (m[2] * m[7] - m[1] * m[8]) * id;
  out[2] = (m[1] * m[5] - m[2] * m[4]) * id;
  out[3] = (m[5] * m[6] - m[3] * m[8]) * id;
  out[4] = (m[0] * m[8] - m[2] * m[6]) * id;
  out[5] = (m[2] * m[3] - m[0] * m[5]) * id;
  out[6] = (m[3] * m[7] - m[4] * m[6]) * id;
  out[7] = (m[1] * m[6] - m[0] * m[7]) * id;
  out[8] = (m[0] * m[4] - m[1] * m[3]) * id;
  return true;
}

/* AOSP View coordinate transforms preserve the caller's matrix. Global
 * operations pre-concatenate; local operations post-concatenate inverses. */
static bool view_transform_coordinates(struct dvm *vm, dvm_ref self,
                                       const union dvm_value *args, int nargs,
                                       union dvm_value *out)
{
  dvm_ref target = nargs ? ARG(0).l : 0;
  if (!target) {
    dvm__throw(vm, "java/lang/NullPointerException", "matrix");
    return false;
  }
  const bool local = builtin_is("transformMatrixToLocal");
  union dvm_value parent = {0}, own = {0}, ignored = {0};
  (void)(dvm_get_field)(vm, self, "parent", "Landroid/view/ViewParent;", &parent);
  bool parent_view = parent.l && ui_is_a(vm, parent.l, "android/view/View");
  if (parent_view && !am_vcall(vm, parent.l,
                               local ? "transformMatrixToLocal" : "transformMatrixToGlobal",
                               "(Landroid/graphics/Matrix;)V", args, 1, &ignored)) return false;
  if (!view_get_matrix(vm, self, NULL, 0, &own)) return false;
  float *m = matrix_values(vm, target), *v = matrix_values(vm, own.l);
  if (!m || !v) return false;
  float shift[9];
  mat_identity(shift);
  if (parent_view) {
    float direction = local ? 1.f : -1.f;
    shift[2] = direction * rt_get_int(vm, parent.l, "scrollX");
    shift[5] = direction * rt_get_int(vm, parent.l, "scrollY");
    if (local) mat_mul(m, shift, m);
    else mat_mul(m, m, shift);
  }
  float direction = local ? -1.f : 1.f;
  shift[2] = direction * rt_get_int(vm, self, "left");
  shift[5] = direction * rt_get_int(vm, self, "top");
  if (local) {
    mat_mul(m, shift, m);
    float inverse[9];
    if (mat_invert(v, inverse)) mat_mul(m, inverse, m);
  } else {
    mat_mul(m, m, shift);
    mat_mul(m, m, v);
  }
  RETV();
}

/* The transform an op names, from its arguments: scale (sx, sy[, px, py]),
 * translate (dx, dy), rotate (deg[, px, py]), skew (kx, ky[, px, py]). */
static void mat_of_op(const char *op, const union dvm_value *args, int nargs,
                      float t[9])
{
  memset(t, 0, 9 * sizeof *t);
  t[0] = t[4] = t[8] = 1.0f;
  float px = 0, py = 0;
  if (strstr(op, "Scale")) {
    t[0] = ARG(0).f;
    t[4] = ARG(1).f;
    if (nargs >= 4) {
      px = ARG(2).f;
      py = ARG(3).f;
    }
  } else if (strstr(op, "Translate")) {
    t[2] = ARG(0).f;
    t[5] = ARG(1).f;
    return;
  } else if (strstr(op, "Rotate")) {
    const double r = (double)ARG(0).f * M_PI / 180.0;
    const float c = rotation_snap_zero((float)cos(r)), s = rotation_snap_zero((float)sin(r));
    t[0] = c;
    t[1] = -s;
    t[3] = s;
    t[4] = c;
    if (nargs >= 3) {
      px = ARG(1).f;
      py = ARG(2).f;
    }
  } else if (strstr(op, "Skew")) {
    t[1] = ARG(0).f;
    t[3] = ARG(1).f;
    if (nargs >= 4) {
      px = ARG(2).f;
      py = ARG(3).f;
    }
  }
  /* About a pivot: T(p) x op x T(-p). */
  if (px || py) {
    t[2] = px - t[0] * px - t[1] * py;
    t[5] = py - t[3] * px - t[4] * py;
  }
}

static bool matrix_op(struct dvm *vm, dvm_ref self,
                      const union dvm_value *args, int nargs,
                      union dvm_value *out)
{
  float *m = matrix_values(vm, self);
  if (!m) return false;
  const char *n = builtin_name(vm);
  if (dvm_streq(n,"setConcat") || dvm_streq(n,"preConcat") ||
      dvm_streq(n,"postConcat")) {
    float *a = ARG(0).l ? matrix_values(vm, ARG(0).l) : NULL;
    m = matrix_values(vm, self);
    if (!a) {
      dvm__throw(vm, "java/lang/NullPointerException", "matrix");
      return false;
    }
    float r[9];
    if (dvm_streq(n,"setConcat")) {
      float *b = ARG(1).l ? matrix_values(vm, ARG(1).l) : NULL;
      a = matrix_values(vm, ARG(0).l);
      m = matrix_values(vm, self);
      if (!b) {
        dvm__throw(vm, "java/lang/NullPointerException", "b");
        return false;
      }
      mat_mul(r, a, b);
    } else if (n[1] == 'r') {
      mat_mul(r, m, a);
    } else {
      mat_mul(r, a, m);
    }
    memcpy(m, r, sizeof r);
    RETI(1);
  }
  float t[9];
  mat_of_op(n, args, nargs, t);
  if (!strncmp(n, "set", 3)) memcpy(m, t, sizeof t);
  else if (!strncmp(n, "pre", 3)) mat_mul(m, m, t);
  else mat_mul(m, t, m);
  if (!strncmp(n, "set", 3)) RETV();
  RETI(1);
}

static bool matrix_init(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)out;
  float *m = matrix_values(vm, self);
  float *src = nargs && ARG(0).l ? matrix_values(vm, ARG(0).l) : NULL;
  m = matrix_values(vm, self);
  if (m && src) memcpy(m, src, 9 * sizeof *m);
  RETV();
}

static bool matrix_reset(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  float *m = matrix_values(vm, self);
  if (m) {
    memset(m, 0, 9 * sizeof *m);
    m[0] = m[4] = m[8] = 1.0f;
  }
  RETV();
}

/* set(Matrix) / setValues(float[9]) / getValues(float[9]). */
static bool matrix_copy(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)nargs;
  (void)out;
  const char *n = builtin_name(vm);
  float *m = matrix_values(vm, self);
  if (dvm_streq(n,"set")) {
    if (!ARG(0).l) return matrix_reset(vm, self, args, 0, out);
    float *src = matrix_values(vm, ARG(0).l);
    m = matrix_values(vm, self);
    memcpy(m, src, 9 * sizeof *m);
    RETV();
  }
  struct dvm_object *a = ARG(0).l ? dvm__obj(vm, ARG(0).l) : NULL;
  if (!a || a->length < 9) {
    dvm__throw(vm, "java/lang/ArrayIndexOutOfBoundsException", "values");
    return false;
  }
  if (dvm_streq(n,"setValues")) memcpy(m, a->data, 9 * sizeof *m);
  else memcpy(a->data, m, 9 * sizeof *m);
  RETV();
}

static bool matrix_isIdentity(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)args;
  (void)nargs;
  const float *m = matrix_values(vm, self);
  static const float id[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
  RETI(m && !memcmp(m, id, sizeof id));
}

static bool matrix_invert(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)nargs;
  float *m = matrix_values(vm, self), inv[9];
  if (!m || !mat_invert(m, inv)) RETI(0);
  if (ARG(0).l) {
    float *d = matrix_values(vm, ARG(0).l);
    if (d) memcpy(d, inv, sizeof inv);
  }
  RETI(1);
}

/* mapPoints(float[] pts): in place, as x,y pairs. */
static bool matrix_mapPoints(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  (void)nargs;
  (void)out;
  const float *m = matrix_values(vm, self);
  struct dvm_object *a = ARG(0).l ? dvm__obj(vm, ARG(0).l) : NULL;
  if (!m || !a) RETV();
  float *p = a->data;
  for (uint32_t i = 0; i + 1 < a->length; i += 2)
    mat_map(m, p[i], p[i + 1], &p[i], &p[i + 1]);
  RETV();
}

static bool matrix_map_rect(struct dvm *vm, dvm_ref self,
                            const union dvm_value *args, int nargs,
                            union dvm_value *out)
{
  dvm_ref dst = ARG(0).l, src = nargs > 1 ? ARG(1).l : dst;
  if (!dst || !src) {
    dvm__throw(vm, "java/lang/NullPointerException", "rect");
    return false;
  }
  float bounds[4];
  const char *edges[] = {"left", "top", "right", "bottom"};
  for (int i = 0; i < 4; ++i) bounds[i] = view_transform_value(vm, src, edges[i]);
  const float *m = matrix_values(vm, self);
  if (!m) return false;
  float xs[4], ys[4];
  for (int i = 0; i < 4; ++i)
    mat_map(m, bounds[(i & 1) ? 2 : 0], bounds[(i & 2) ? 3 : 1], &xs[i], &ys[i]);
  float result[] = {xs[0], ys[0], xs[0], ys[0]};
  for (int i = 1; i < 4; ++i) {
    result[0] = fminf(result[0], xs[i]);
    result[1] = fminf(result[1], ys[i]);
    result[2] = fmaxf(result[2], xs[i]);
    result[3] = fmaxf(result[3], ys[i]);
  }
  for (int i = 0; i < 4; ++i)
    (void)(dvm_set_field)(vm, dst, edges[i], "F", (union dvm_value) {
    .f = result[i]
  });
  RETI(m[6] == 0.f && m[7] == 0.f && m[8] == 1.f &&
       ((m[1] == 0.f && m[3] == 0.f && m[0] != 0.f && m[4] != 0.f) ||
        (m[0] == 0.f && m[4] == 0.f && m[1] != 0.f && m[3] != 0.f)));
}

/* android.opengl.Matrix uses column-major float[16] matrices. Preserve
 * Java's per-element bounds behavior, including writes before an exception. */
static bool gl_matrix_identity(struct dvm *vm, dvm_ref self,
                                const union dvm_value *args, int nargs,
                                union dvm_value *out)
{
  (void)self;
  (void)out;
  if (nargs < 2) return false;
  if (!args[0].l) {
    dvm__throw(vm,"java/lang/NullPointerException","matrix == null");
    return false;
  }
  const uint32_t length = dvm_array_length(vm,args[0].l);
  float *matrix = dvm_array_data(vm,args[0].l);
  const int32_t offset = args[1].i;
  for (int i = 0; i < 16; ++i) {
    const int64_t index = (int64_t)offset + i;
    if (index < 0 || index >= length) {
      dvm__throw(vm,"java/lang/ArrayIndexOutOfBoundsException","matrix index out of bounds");
      return false;
    }
    matrix[index] = 0.0f;
  }
  for (int i = 0; i < 16; i += 5) matrix[offset + i] = 1.0f;
  return true;
}
static const struct rt_method rt_gl_matrix[] = {
  M("<init>","()V",nop_void),
  SM("setIdentityM","([FI)V",gl_matrix_identity),
  M_END
};

static const struct rt_method rt_matrix[] = {
  M("<init>", "()V", matrix_init),
  M("<init>", "(Landroid/graphics/Matrix;)V", matrix_init),
  M("reset", "()V", matrix_reset),
  M("set", "(Landroid/graphics/Matrix;)V", matrix_copy),
  M("setValues", "([F)V", matrix_copy),
  M("getValues", "([F)V", matrix_copy),
  M("isIdentity", "()Z", matrix_isIdentity),
  M("invert", "(Landroid/graphics/Matrix;)Z", matrix_invert),
  M("mapPoints", "([F)V", matrix_mapPoints),
  M("mapRect", "(Landroid/graphics/RectF;)Z", matrix_map_rect),
  M("mapRect", "(Landroid/graphics/RectF;Landroid/graphics/RectF;)Z", matrix_map_rect),
  M("setScale", "(FF)V", matrix_op), M("setScale", "(FFFF)V", matrix_op),
  M("preScale", "(FF)Z", matrix_op), M("preScale", "(FFFF)Z", matrix_op),
  M("postScale", "(FF)Z", matrix_op), M("postScale", "(FFFF)Z", matrix_op),
  M("setTranslate", "(FF)V", matrix_op),
  M("preTranslate", "(FF)Z", matrix_op),
  M("postTranslate", "(FF)Z", matrix_op),
  M("setRotate", "(F)V", matrix_op), M("setRotate", "(FFF)V", matrix_op),
  M("preRotate", "(F)Z", matrix_op), M("preRotate", "(FFF)Z", matrix_op),
  M("postRotate", "(F)Z", matrix_op), M("postRotate", "(FFF)Z", matrix_op),
  M("setSkew", "(FF)V", matrix_op), M("setSkew", "(FFFF)V", matrix_op),
  M("preSkew", "(FF)Z", matrix_op), M("postSkew", "(FF)Z", matrix_op),
  M("setConcat", "(Landroid/graphics/Matrix;Landroid/graphics/Matrix;)Z",
  matrix_op),
  M("preConcat", "(Landroid/graphics/Matrix;)Z", matrix_op),
  M("postConcat", "(Landroid/graphics/Matrix;)Z", matrix_op),
  M_END,
};

/* Software Canvas. Bitmap storage is straight ARGB; sampling and blending
 * operate on premultiplied colours so transparent texels cannot bleed RGB. */
struct canvas_clip {
  float inverse[9], rect[4];
  unsigned char *mask;
  uint64_t mask_key[2];
  int mask_width,mask_height,mask_x,mask_y; /* mask covers [mask_x,+mask_width) x [mask_y,+mask_height) */
  float bounds[4]; /* conservative device bounds for finite affine maps */
  int operation; /* Region.Op: difference, intersect, union, xor, reverse difference, replace */
  bool singular, bounded, simple;
};
struct canvas_save {
  float matrix[9];
  size_t clips;
  struct rt_bitmap *layer,*parent;
  struct color_filter_state filter;
  unsigned alpha;
  int mode;
};
enum render_dep_kind { RENDER_DEP_NODE, RENDER_DEP_BITMAP, RENDER_DEP_OBJECT };
struct render_dep {
  dvm_ref ref;
  enum render_dep_kind kind;
};
enum render_command_kind { RENDER_CALL, RENDER_TEXT, RENDER_NODE, RENDER_CHILD, RENDER_Z_ON, RENDER_Z_OFF };
struct render_command {
  struct dvm_method *method;
  union dvm_value args[8];
  unsigned owned_args;
  int nargs;
  enum render_command_kind kind;
  union {
    struct luna_text_run text;
    float node_matrix[9];
  };
};
struct canvas_state {
  struct render_command *commands;
  size_t command_count, command_capacity;
  bool recording, recording_active;
  int32_t viewport_width, viewport_height;
  struct canvas_save *saved;
  struct rt_bitmap *target;
  struct canvas_clip *clip;
  size_t count, capacity, clips, clip_capacity;
  bool clip_cache_valid,clip_simple,clip_tail_intersect;
  bool clip_single_mask;
  size_t clip_mask_index;
  /* Several intersected masks (rounded corners nested in rounded corners) folded into one
   * byte-per-pixel coverage buffer, rebuilt when the clip stack changes. */
  bool clip_merged_on;
  unsigned char *clip_merged;
  size_t clip_merged_capacity;
  int clip_merged_x,clip_merged_y,clip_merged_w,clip_merged_h;
  size_t clip_prefix;
  float clip_bounds[4];
  bool query_clip_valid;
  int query_clip[4],query_width,query_height;
  /* The canvas a View is captured on is the one a window's renderer hands its
   * views, which is hardware accelerated: an app that asks (Compose does, to
   * choose between recording a layer into a RenderNode and drawing it again each
   * time) is told so. */
  bool accelerated;
  /* A display list is immutable once recorded; `serial` names it, and the scan
   * of its commands (render_list_scan) is done once.  `deps` are the live
   * objects it draws from, whose own state decides whether replaying it again
   * would give the same pixels. */
  uint64_t serial;
  bool scanned, unsafe;
  struct render_dep *deps;
  size_t ndeps;
  /* A capture clears its bitmap only when something is about to draw on it, so
   * a replay of a RenderNode tree identical to the previous capture's can leave
   * the picture the bitmap already holds.  See canvas_draw_render_node. */
  bool tracking, defer_clear, clear_partial;
  int clear_area[4];
  unsigned direct_ops, replays;
  int replay_depth;
  bool cur_sig_ok, last_sig_ok;
  uint64_t cur_sig, last_sig;
  uint32_t last_gen;
  struct rt_bitmap *last_dst;
};

static void canvas_layer_free(struct rt_bitmap *layer)
{
  if(layer) {
    free(layer->px);
    free(layer);
  }
}

static void canvas_destroy(void *data)
{
  struct canvas_state *s = data;
  if (!s) return;
  for(size_t i=0; i<s->clips; ++i) free(s->clip[i].mask);
  for(size_t i=0; i<s->command_count; ++i)
    if(s->commands[i].kind==RENDER_TEXT) free(s->commands[i].text.glyphs);
  free(s->commands);
  free(s->deps);
  for(size_t i=0; i<s->count; ++i) if(s->saved[i].layer) canvas_layer_free(s->saved[i].layer);
  free(s->saved);
  free(s->clip);
  free(s->clip_merged);
  free(s);
}

static struct canvas_state *canvas_state(struct dvm *vm, dvm_ref self)
{
  struct dvm_object *o = dvm__obj(vm, self);
  if (!o) return NULL;
  if (!o->data) {
    o->data = calloc(1, sizeof(struct canvas_state));
    o->data_destroy = canvas_destroy;
    if (!o->data) dvm__throw(vm, "java/lang/OutOfMemoryError", "Canvas state");
  }
  return o->data;
}

/* Native layers share device coordinates with the base bitmap. No temporary
 * Java Bitmap is created, and native storage is released on restore/reset. */
/* The bitmap a canvas draws on, for callers that only need its size. */
static struct rt_bitmap *canvas_bitmap_peek(struct dvm *vm,dvm_ref self)
{
  struct canvas_state *state=canvas_state(vm,self);
  if(state && state->target) return state->target;
  union dvm_value bitmap= {0};
  (dvm_get_field)(vm,self,"bitmap","Landroid/graphics/Bitmap;",&bitmap);
  return bitmap_of(vm,bitmap.l);
}
/* The clear a capture put off (see canvas_state::defer_clear). */
static void canvas_settle(struct canvas_state *s,struct rt_bitmap *bm)
{
  if(!s || !s->defer_clear || !bm) return;
  s->defer_clear=false;
  if(s->clear_partial) {
    const int *a=s->clear_area;
    for(int y=a[1]; y<a[3]; ++y)
      memset(bm->px+(size_t)y*bm->w+a[0],0,(size_t)(a[2]-a[0])*sizeof *bm->px);
  } else memset(bm->px,0,(size_t)bm->w*bm->h*sizeof *bm->px);
  ++bm->gen;
}
/* The bitmap a canvas is about to draw on.  Anything that rasterises asks for it
 * here, which is what makes a deferred clear safe: nothing can draw before it. */
static struct rt_bitmap *canvas_bitmap(struct dvm *vm,dvm_ref self)
{
  struct canvas_state *state=canvas_state(vm,self);
  struct rt_bitmap *bm=canvas_bitmap_peek(vm,self);
  if(state && bm) {
    if(state->tracking && !state->replay_depth) ++state->direct_ops;
    canvas_settle(state,bm);
  }
  return bm;
}
static void canvas_restore_layer(struct dvm *,dvm_ref,struct canvas_state *,struct canvas_save *);

static void canvas_read_matrix(struct dvm *vm, dvm_ref self, float matrix[9])
{
  const float identity[9] = {1,0,0,0,1,0,0,0,1};
  union dvm_value ref = {0};
  (void)(dvm_get_field)(vm, self, "matrix", "Landroid/graphics/Matrix;", &ref);
  const float *values = ref.l ? matrix_values(vm, ref.l) : NULL;
  memcpy(matrix, values ? values : identity, 9*sizeof *matrix);
}

static bool canvas_write_matrix(struct dvm *vm, dvm_ref self, const float matrix[9])
{
  union dvm_value ref = {0};
  (void)(dvm_get_field)(vm, self, "matrix", "Landroid/graphics/Matrix;", &ref);
  if (!ref.l) {
    ref.l = dvm_new_object(vm, dvm_find_class(vm, "android/graphics/Matrix"));
    if (!ref.l) return false;
    (void)(dvm_set_field)(vm, self, "matrix", "Landroid/graphics/Matrix;", ref);
  }
  float *values = matrix_values(vm, ref.l);
  if (!values) return false;
  memcpy(values, matrix, 9*sizeof *matrix);
  return true;
}

static bool canvas_push_state(struct dvm *vm,dvm_ref self,struct canvas_state *s)
{
  if(s->count==s->capacity) {
    size_t capacity=s->capacity ? s->capacity*2 : 8;
    if(capacity<s->capacity || capacity>SIZE_MAX/sizeof *s->saved) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","Canvas save stack");
      return false;
    }
    struct canvas_save *grown=realloc(s->saved,capacity*sizeof *grown);
    if(!grown) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","Canvas save stack");
      return false;
    }
    s->saved=grown;
    s->capacity=capacity;
  }
  memset(&s->saved[s->count],0,sizeof *s->saved);
  canvas_read_matrix(vm,self,s->saved[s->count].matrix);
  s->saved[s->count].clips=s->clips;
  ++s->count;
  return true;
}

static bool canvas_save_api(struct dvm *vm, dvm_ref self,
                            const union dvm_value *args, int nargs,
                            union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct canvas_state *s = canvas_state(vm, self);
  if (!s) return false;
  const char *name = builtin_name(vm);
  if (dvm_streq(name,"getSaveCount")) RETI((int32_t)s->count+1);
  if (dvm_streq(name,"save")) {
    if(!canvas_push_state(vm,self,s)) return false;
    RETI((int32_t)s->count);
  }
  int32_t target = dvm_streq(name,"restoreToCount") ? ARG(0).i : (int32_t)s->count;
  if (target < 1) {
    dvm__throw(vm,"java/lang/IllegalStateException","Underflow in restore");
    return false;
  }
  if ((size_t)target > s->count) RETV();
  while(s->count>=(size_t)target) {
    struct canvas_save *saved=&s->saved[s->count-1];
    if(!canvas_write_matrix(vm,self,saved->matrix)) return false;
    for(size_t i=saved->clips; i<s->clips; ++i) {
      free(s->clip[i].mask);
      s->clip[i].mask=NULL;
    }
    s->clips=saved->clips;
    s->clip_cache_valid=false;
    s->query_clip_valid=false;
    if(saved->layer) canvas_restore_layer(vm,self,s,saved);
    --s->count;
  }
  RETV();
}

static bool canvas_transform(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  (void)nargs;
  float current[9], op[9] = {1,0,0,0,1,0,0,0,1};
  const char *name = builtin_name(vm);
  if (dvm_streq(name,"concat")) {
    if (!ARG(0).l) RETV();
    const float *matrix = matrix_values(vm,ARG(0).l);
    if (!matrix) return false;
    memcpy(op,matrix,sizeof op);
  } else if (dvm_streq(name,"translate")) {
    op[2]=ARG(0).f;
    op[5]=ARG(1).f;
  }
  else if (dvm_streq(name,"scale")) {
    op[0]=ARG(0).f;
    op[4]=ARG(1).f;
    /* scale(sx, sy, px, py) is translate(px,py), scale(sx,sy), translate(-px,-py). */
    if(nargs==4) {
      op[2]=ARG(2).f-op[0]*ARG(2).f;
      op[5]=ARG(3).f-op[4]*ARG(3).f;
    }
  }
  else if (dvm_streq(name,"skew")) {
    op[1]=ARG(0).f;
    op[3]=ARG(1).f;
  }
  else {
    float radians=ARG(0).f*(float)(M_PI/180.0);
    op[0]=op[4]=cosf(radians);
    op[3]=sinf(radians);
    op[1]=-op[3];
    if(nargs==3) {
      float px=ARG(1).f,py=ARG(2).f;
      op[2]=px-op[0]*px-op[1]*py;
      op[5]=py-op[3]*px-op[4]*py;
    }
  }
  canvas_read_matrix(vm,self,current);
  mat_mul(current,current,op);
  if (!canvas_write_matrix(vm,self,current)) return false;
  RETV();
}

static void canvas_prepare_clip(struct canvas_state *s)
{
  if(!s || s->clip_cache_valid) return;
  s->clip_simple=true;
  s->clip_single_mask=false;
  s->clip_merged_on=false;
  s->clip_prefix=0;
  s->clip_bounds[0]=s->clip_bounds[1]=-INFINITY;
  s->clip_bounds[2]=s->clip_bounds[3]=INFINITY;
  for(size_t i=0; i<s->clips; ++i) {
    const struct canvas_clip *clip=&s->clip[i];
    if(!clip->simple || clip->operation!=1 || clip->mask) {
      s->clip_simple=false;
      break;
    }
    s->clip_bounds[0]=fmaxf(s->clip_bounds[0],clip->bounds[0]);
    s->clip_bounds[1]=fmaxf(s->clip_bounds[1],clip->bounds[1]);
    s->clip_bounds[2]=fminf(s->clip_bounds[2],clip->bounds[2]);
    s->clip_bounds[3]=fminf(s->clip_bounds[3],clip->bounds[3]);
    ++s->clip_prefix;
  }
  /* Past the rectangular prefix, a clip made only of intersections (a rounded
   * corner mask over a rectangle is the usual one) is inside exactly when every
   * member is: no operation switch, and the first miss decides. */
  s->clip_tail_intersect=true;
  for(size_t i=s->clip_prefix; i<s->clips; ++i)
    if(s->clip[i].operation!=1) {
      s->clip_tail_intersect=false;
      break;
    }
  /* Intersections commute. A single device mask with any number of axis
   * aligned rectangles needs only one alpha lookup per pixel; fold rectangles
   * even when they were pushed after that mask. Other region operations keep
   * their ordered evaluation below. */
  if (!s->clip_simple && s->clip_tail_intersect) {
    size_t complex_count=0,mask_index=0;
    for (size_t i=0;i<s->clips;++i) {
      const struct canvas_clip *c=&s->clip[i];
      if (c->simple && !c->mask) {
        s->clip_bounds[0]=fmaxf(s->clip_bounds[0],c->bounds[0]);
        s->clip_bounds[1]=fmaxf(s->clip_bounds[1],c->bounds[1]);
        s->clip_bounds[2]=fminf(s->clip_bounds[2],c->bounds[2]);
        s->clip_bounds[3]=fminf(s->clip_bounds[3],c->bounds[3]);
      } else {
        ++complex_count;
        mask_index=i;
      }
    }
    const struct canvas_clip *c=&s->clip[mask_index];
    if (complex_count==1 && c->mask && c->mask_x>=0 && c->mask_y>=0 &&
        c->mask_width>0 && c->mask_height>0 && c->mask_x<=INT_MAX-c->mask_width && c->mask_y<=INT_MAX-c->mask_height) {
      s->clip_single_mask=true;
      s->clip_mask_index=mask_index;
      s->clip_bounds[0]=fmaxf(s->clip_bounds[0],(float)c->mask_x);
      s->clip_bounds[1]=fmaxf(s->clip_bounds[1],(float)c->mask_y);
      s->clip_bounds[2]=fminf(s->clip_bounds[2],(float)(c->mask_x+c->mask_width));
      s->clip_bounds[3]=fminf(s->clip_bounds[3],(float)(c->mask_y+c->mask_height));
    }
  }
  /* Two or more masks: every member is an intersection, so fold them all into one
   * coverage buffer over the common area.  One lookup per pixel then replaces a walk
   * over every mask for every pixel of every fill. */
  if (!s->clip_simple && s->clip_tail_intersect && !s->clip_single_mask) {
    bool ok=true;
    float b[4]={s->clip_bounds[0],s->clip_bounds[1],s->clip_bounds[2],s->clip_bounds[3]};
    for (size_t i=0;i<s->clips && ok;++i) {
      const struct canvas_clip *c=&s->clip[i];
      if (c->simple && !c->mask) continue;
      if (!c->mask || c->mask_width<=0 || c->mask_height<=0 || c->mask_x<0 || c->mask_y<0 ||
          c->mask_x>INT_MAX-c->mask_width || c->mask_y>INT_MAX-c->mask_height) { ok=false; break; }
      b[0]=fmaxf(b[0],(float)c->mask_x);
      b[1]=fmaxf(b[1],(float)c->mask_y);
      b[2]=fminf(b[2],(float)(c->mask_x+c->mask_width));
      b[3]=fminf(b[3],(float)(c->mask_y+c->mask_height));
    }
    if (ok && b[0]<b[2] && b[1]<b[3] && b[2]-b[0]<=16384.f && b[3]-b[1]<=16384.f) {
      int x0=(int)floorf(b[0]),y0=(int)floorf(b[1]),x1=(int)ceilf(b[2]),y1=(int)ceilf(b[3]);
      size_t w=(size_t)(x1-x0),h=(size_t)(y1-y0);
      if (w*h>s->clip_merged_capacity) {
        unsigned char *grown=realloc(s->clip_merged,w*h);
        if (grown) { s->clip_merged=grown; s->clip_merged_capacity=w*h; }
      }
      if (w*h<=s->clip_merged_capacity) {
        unsigned char *dst=s->clip_merged;
        memset(dst,1,w*h);
        for (size_t i=0;i<s->clips;++i) {
          const struct canvas_clip *c=&s->clip[i];
          if (!c->mask) continue;
          for (size_t y=0;y<h;++y) {
            const unsigned char *src=c->mask+4*((size_t)(y0+(int)y-c->mask_y)*c->mask_width+(size_t)(x0-c->mask_x))+3;
            unsigned char *row=dst+y*w;
            for (size_t x=0;x<w;++x) row[x]&=src[4*x]!=0;
          }
        }
        s->clip_bounds[0]=b[0]; s->clip_bounds[1]=b[1];
        s->clip_bounds[2]=b[2]; s->clip_bounds[3]=b[3];
        s->clip_merged_x=x0; s->clip_merged_y=y0;
        s->clip_merged_w=(int)w; s->clip_merged_h=(int)h;
        s->clip_merged_on=true;
      }
    }
  }
  s->clip_cache_valid=true;
}

static inline bool canvas_clip_mask_contains(const struct canvas_state *s,float x,float y)
{
  if (!(x>=s->clip_bounds[0] && y>=s->clip_bounds[1] && x<s->clip_bounds[2] && y<s->clip_bounds[3])) return false;
  if (s->clip_merged_on) {
    unsigned mx=(unsigned)((int)x-s->clip_merged_x),my=(unsigned)((int)y-s->clip_merged_y);
    return mx<(unsigned)s->clip_merged_w && my<(unsigned)s->clip_merged_h &&
           s->clip_merged[(size_t)my*(unsigned)s->clip_merged_w+mx];
  }
  const struct canvas_clip *c=&s->clip[s->clip_mask_index];
  /* Bounds above make x/y finite, nonnegative and representable as int.
   * Truncation then equals floor, including fractional pixel centres. */
  unsigned px=(unsigned)((int)x-c->mask_x),py=(unsigned)((int)y-c->mask_y);
  return px<(unsigned)c->mask_width && py<(unsigned)c->mask_height &&
      c->mask[4*((size_t)py*c->mask_width+px)+3]!=0;
}

/* Whether the pixel centre (x, y) is inside one clip, ignoring how it combines. */
static inline bool canvas_clip_member(const struct canvas_clip *c,float x,float y)
{
  if(c->simple)
    return x>=c->bounds[0] && y>=c->bounds[1] && x<c->bounds[2] && y<c->bounds[3];
  if(c->mask) {
    int px=(int)floorf(x)-c->mask_x,py=(int)floorf(y)-c->mask_y;
    return px>=0 && py>=0 && px<c->mask_width && py<c->mask_height &&
           c->mask[4*((size_t)py*c->mask_width+px)+3]!=0;
  }
  float lx=0,ly=0;
  if (!c->singular) mat_map(c->inverse,x,y,&lx,&ly);
  return !c->singular && isfinite(lx) && isfinite(ly) &&
         lx>=c->rect[0] && lx<c->rect[2] && ly>=c->rect[1] && ly<c->rect[3];
}

static bool canvas_clip_contains_general(struct canvas_state *s, float x, float y)
{
  canvas_prepare_clip(s);
  if(s && s->clip_simple) return x>=s->clip_bounds[0] && y>=s->clip_bounds[1] &&
                                   x<s->clip_bounds[2] && y<s->clip_bounds[3];
  if(s && (s->clip_single_mask || s->clip_merged_on)) return canvas_clip_mask_contains(s,x,y);
  /* Collapse the rectangular intersection prefix even when a later path
   * makes the clip complex. Later UNION/XOR/REPLACE still see this result. */
  bool result=!s || !s->clip_prefix ||
              (x>=s->clip_bounds[0] && y>=s->clip_bounds[1] &&
               x<s->clip_bounds[2] && y<s->clip_bounds[3]);
  if(s && s->clip_tail_intersect) {
    if(!result) return false;
    for(size_t i=s->clip_prefix; i<s->clips; ++i)
      if(!canvas_clip_member(&s->clip[i],x,y)) return false;
    return true;
  }
  for (size_t i=s ? s->clip_prefix : 0; s && i<s->clips; ++i) {
    const struct canvas_clip *c=&s->clip[i];
    const bool inside=canvas_clip_member(c,x,y);
    switch(c->operation) {
    case 0:
      result=result && !inside;
      break;
    case 1:
      result=result && inside;
      break;
    case 2:
      result=result || inside;
      break;
    case 3:
      result=result!=inside;
      break;
    case 4:
      result=inside && !result;
      break;
    case 5:
      result=inside;
      break;
    }
  }
  return result;
}

/* The test every pixel of every raster loop makes.  A rectangular clip and a
 * clip of intersections only (rectangles and path masks) are answered here, in
 * the caller's loop; anything else, or a clip not prepared yet, takes the
 * general route above. */
static inline bool canvas_clip_contains(struct canvas_state *s, float x, float y)
{
  if(s && s->clip_cache_valid) {
    if(s->clip_simple)
      return x>=s->clip_bounds[0] && y>=s->clip_bounds[1] &&
             x<s->clip_bounds[2] && y<s->clip_bounds[3];
    if(s->clip_single_mask || s->clip_merged_on) return canvas_clip_mask_contains(s,x,y);
    if(s->clip_tail_intersect) {
      if(!(x>=s->clip_bounds[0] && y>=s->clip_bounds[1] &&
           x<s->clip_bounds[2] && y<s->clip_bounds[3])) return false;
      for(size_t i=s->clip_prefix; i<s->clips; ++i)
        if(!canvas_clip_member(&s->clip[i],x,y)) return false;
      return true;
    }
  }
  return canvas_clip_contains_general(s,x,y);
}

struct canvas_mask_rows {
  const unsigned char *alpha;
  size_t pitch, step;
  int top;
  struct canvas_state *general;
};

static struct canvas_mask_rows canvas_clip_mask_rows(struct canvas_state *s, int limits[4])
{
  /* At these coordinates the float pixel centre is exactly x + 0.5. */
  if (!s || !s->clip_cache_valid || !(s->clip_single_mask || s->clip_merged_on) ||
      limits[0]<0 || limits[1]<0 || limits[2]>(1<<23) || limits[3]>(1<<23))
    return (struct canvas_mask_rows){.general=s};

  for (int axis=0; axis<2; ++axis) {
    const double lo=ceil((double)s->clip_bounds[axis]-.5);
    const double hi=ceil((double)s->clip_bounds[axis+2]-.5);
    if (lo>limits[axis]) limits[axis]=lo>=limits[axis+2] ? limits[axis+2] : (int)lo;
    if (hi<limits[axis+2]) limits[axis+2]=hi<=limits[axis] ? limits[axis] : (int)hi;
  }
  if (limits[0]>=limits[2] || limits[1]>=limits[3]) return (struct canvas_mask_rows){0};

  if (s->clip_merged_on) {
    const size_t pitch=(size_t)s->clip_merged_w;
    return (struct canvas_mask_rows){
      .alpha=s->clip_merged+(size_t)(limits[1]-s->clip_merged_y)*pitch+(limits[0]-s->clip_merged_x),
      .pitch=pitch, .step=1, .top=limits[1]
    };
  }
  const struct canvas_clip *c=&s->clip[s->clip_mask_index];
  const size_t pitch=(size_t)c->mask_width*4;
  return (struct canvas_mask_rows){
    .alpha=c->mask+(size_t)(limits[1]-c->mask_y)*pitch+(size_t)(limits[0]-c->mask_x)*4+3,
    .pitch=pitch, .step=4, .top=limits[1]
  };
}

static inline const unsigned char *canvas_clip_mask_row(const struct canvas_mask_rows *clip, int y)
{
  return clip->alpha ? clip->alpha+(size_t)(y-clip->top)*clip->pitch : NULL;
}

/* Intersections cannot affect pixels outside their mapped bounds. Differences
 * do not shrink this conservative rectangle; their exact shape is still
 * tested by canvas_clip_contains. Saved clips carry their bounds with them. */
static void canvas_clip_limits(struct canvas_state *s,
                               const struct rt_bitmap *bm, int limits[4])
{
  float bounds[4] = {0, 0, (float)bm->w, (float)bm->h};
  for (size_t i = 0; s && i < s->clips; ++i) {
    const struct canvas_clip *c = &s->clip[i];
    float region[4]= {0,0,(float)bm->w,(float)bm->h};
    if(c->bounded) memcpy(region,c->bounds,sizeof region);
    if(c->operation==1) {
      bounds[0]=fmaxf(bounds[0],region[0]);
      bounds[1]=fmaxf(bounds[1],region[1]);
      bounds[2]=fminf(bounds[2],region[2]);
      bounds[3]=fminf(bounds[3],region[3]);
    } else if(c->operation==2 || c->operation==3) {
      bounds[0]=fminf(bounds[0],region[0]);
      bounds[1]=fminf(bounds[1],region[1]);
      bounds[2]=fmaxf(bounds[2],region[2]);
      bounds[3]=fmaxf(bounds[3],region[3]);
    } else if(c->operation>=4) memcpy(bounds,region,sizeof bounds);
    bounds[0]=fmaxf(0,bounds[0]);
    bounds[1]=fmaxf(0,bounds[1]);
    bounds[2]=fminf((float)bm->w,bounds[2]);
    bounds[3]=fminf((float)bm->h,bounds[3]);
  }
  if (!(bounds[0] < bounds[2] && bounds[1] < bounds[3])) {
    memset(limits, 0, 4 * sizeof *limits);
    return;
  }
  limits[0] = (int)floorf(bounds[0]);
  limits[1] = (int)floorf(bounds[1]);
  limits[2] = (int)ceilf(bounds[2]);
  limits[3] = (int)ceilf(bounds[3]);
}

static bool canvas_clip_edge(struct canvas_state *s,int begin,int end,int fixed,bool vertical)
{
  for(int i=begin; i<end; ++i)
    if(canvas_clip_contains(s,(vertical?fixed:i)+.5f,(vertical?i:fixed)+.5f)) return true;
  return false;
}

/* Device clip bounds are independent of later matrix changes. Rectangular
 * intersections are constant-time; complex clips only search their edges,
 * caching the tight device bounds until the clip stack or viewport changes. */
static bool canvas_device_clip_bounds(struct canvas_state *s,const struct rt_bitmap *bm,int bounds[4])
{
  if(!bm || bm->w<=0 || bm->h<=0) {
    memset(bounds,0,4*sizeof *bounds);
    return false;
  }
  if(!s->query_clip_valid || s->query_width!=bm->w || s->query_height!=bm->h) {
    int limits[4];
    canvas_clip_limits(s,bm,limits);
    canvas_prepare_clip(s);
    memcpy(s->query_clip,limits,sizeof limits);
    if(!s->clip_simple) {
      int left=limits[0],top=limits[1],right=limits[2],bottom=limits[3];
      while(top<bottom && !canvas_clip_edge(s,left,right,top,false)) ++top;
      while(top<bottom && !canvas_clip_edge(s,left,right,bottom-1,false)) --bottom;
      while(left<right && top<bottom && !canvas_clip_edge(s,top,bottom,left,true)) ++left;
      while(left<right && top<bottom && !canvas_clip_edge(s,top,bottom,right-1,true)) --right;
      if(left>=right || top>=bottom) memset(s->query_clip,0,sizeof s->query_clip);
      else {
        s->query_clip[0]=left;
        s->query_clip[1]=top;
        s->query_clip[2]=right;
        s->query_clip[3]=bottom;
      }
    }
    s->query_width=bm->w;
    s->query_height=bm->h;
    s->query_clip_valid=true;
  }
  memcpy(bounds,s->query_clip,sizeof s->query_clip);
  return bounds[0]<bounds[2] && bounds[1]<bounds[3];
}

static bool canvas_get_clip_bounds(struct dvm *vm,dvm_ref self,
                                   const union dvm_value *args,int nargs,union dvm_value *out)
{
  struct canvas_state *s=canvas_state(vm,self);
  if(!s) return false;
  struct rt_bitmap viewport= {.w=s->viewport_width,.h=s->viewport_height};
  struct rt_bitmap *bm=canvas_bitmap_peek(vm,self);
  if(!bm && s->recording) bm=&viewport;
  int device[4],edges[4]= {0};
  float matrix[9],inverse[9],local[4]= {0};
  canvas_read_matrix(vm,self,matrix);
  bool nonempty=canvas_device_clip_bounds(s,bm,device) && mat_invert(matrix,inverse);
  for(int i=0; nonempty && i<4; ++i) {
    float x,y;
    mat_map(inverse,(float)device[(i&1)?2:0],(float)device[(i&2)?3:1],&x,&y);
    if(!isfinite(x) || !isfinite(y)) {
      nonempty=false;
      break;
    }
    if(!i) {
      local[0]=local[2]=x;
      local[1]=local[3]=y;
    }
    else {
      local[0]=fminf(local[0],x);
      local[1]=fminf(local[1],y);
      local[2]=fmaxf(local[2],x);
      local[3]=fmaxf(local[3],y);
    }
  }
  if(nonempty) for(int i=0; i<4; ++i) edges[i]=paint_metric_int(floorf(local[i]+.5f));
  dvm_ref rect=nargs ? args[0].l : dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Rect"));
  if(!nargs && !rect) return false;
  if(rect) {
    union dvm_value values[4]= {{0}};
    for(int i=0; i<4; ++i) values[i].i=edges[i];
    union dvm_value ignored= {0};
    if(!rect_set(vm,rect,values,4,&ignored)) return false;
  }
  if(nargs) RETI(nonempty);
  RETL(rect);
}

static bool canvas_rect_args(struct dvm *vm, const union dvm_value *args,
                             int nargs, float rect[4])
{
  if (nargs>=4) {
    const struct dvm_method *method=dvm__builtin_method(vm);
    bool ints=method && method->sig[1]=='I';
    for (int i=0; i<4; ++i) rect[i]=ints ? (float)args[i].i : args[i].f;
  } else {
    if (!args[0].l) {
      dvm__throw(vm,"java/lang/NullPointerException","rect");
      return false;
    }
    bool ints=ui_is_a(vm,args[0].l,"android/graphics/Rect");
    const char *fields[]= {"left","top","right","bottom"};
    for (int i=0; i<4; ++i) {
      union dvm_value v= {0};
      (void)(dvm_get_field)(vm,args[0].l,fields[i],ints ? "I" : "F",&v);
      rect[i]=ints ? (float)v.i : v.f;
    }
  }
  return true;
}

static bool canvas_clip_operation(struct dvm *vm,const union dvm_value *args,int nargs,int *operation)
{
  *operation=!strncmp(builtin_name(vm),"clipOut",7) ? 0 : 1;
  if(!strstr(builtin_sig(vm),"Landroid/graphics/Region$Op;")) return true;
  dvm_ref op=args[nargs-1].l;
  union dvm_value value= {0};
  if(op && !(dvm_get_field)(vm,op,"nativeInt","I",&value)) return false;
  if(lunaria_app_target_sdk()>=28 && (!op || (value.i!=0 && value.i!=1))) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Only INTERSECT and DIFFERENCE are allowed");
    return false;
  }
  if(!op) {
    dvm__throw(vm,"java/lang/NullPointerException","op");
    return false;
  }
  if(value.i<0 || value.i>5) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Region.Op");
    return false;
  }
  *operation=value.i;
  return true;
}

/* Pushes `rect` (in the canvas's current coordinates) as a clip; returns false only on failure. */
static bool canvas_clip_push_rect(struct dvm *vm, dvm_ref self, struct canvas_state *s,
                                  int operation, const float rect[4], union dvm_value *out)
{
  struct canvas_clip clip= {0};
  float matrix[9];
  clip.operation=operation;
  memcpy(clip.rect,rect,sizeof clip.rect);
  canvas_read_matrix(vm,self,matrix);
  clip.singular=!mat_invert(matrix,clip.inverse);
  if (clip.singular || !(clip.rect[0] < clip.rect[2] && clip.rect[1] < clip.rect[3])) {
    clip.bounded = true; /* empty intersection, inert difference */
    clip.simple=true;
  } else if (matrix[6] == 0 && matrix[7] == 0 && matrix[8] != 0) {
    clip.bounded = true;
    for (int i = 0; i < 4; ++i) {
      float x, y;
      mat_map(matrix, clip.rect[(i & 1) ? 2 : 0], clip.rect[(i & 2) ? 3 : 1], &x, &y);
      if (!isfinite(x) || !isfinite(y)) {
        clip.bounded = false;
        break;
      }
      if (!i) {
        clip.bounds[0] = clip.bounds[2] = x;
        clip.bounds[1] = clip.bounds[3] = y;
      }
      else {
        clip.bounds[0] = fminf(clip.bounds[0], x);
        clip.bounds[1] = fminf(clip.bounds[1], y);
        clip.bounds[2] = fmaxf(clip.bounds[2], x);
        clip.bounds[3] = fmaxf(clip.bounds[3], y);
      }
    }
    /* Positive axis-aligned maps preserve the rectangle's half-open edges.
     * Reflections, rotation, perspective, paths and differences keep the
     * exact per-clip test. Common nested widget clips reduce to four compares. */
    clip.simple=clip.bounded && matrix[1]==0 && matrix[3]==0 &&
                matrix[0]/matrix[8]>0 && matrix[4]/matrix[8]>0;
    if(clip.simple) for(int i=0; i<4; ++i) clip.bounds[i]=floorf(clip.bounds[i]+.5f);
  }
  if (s->clips==s->clip_capacity) {
    size_t cap=s->clip_capacity ? s->clip_capacity*2 : 8;
    struct canvas_clip *grown=realloc(s->clip,cap*sizeof *grown);
    if (!grown) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","Canvas clip");
      return false;
    }
    s->clip=grown;
    s->clip_capacity=cap;
  }
  s->clip[s->clips++]=clip;
  s->clip_cache_valid=false;
  s->query_clip_valid=false;
  struct rt_bitmap *bm=canvas_bitmap_peek(vm,self);
  struct rt_bitmap viewport= {.w=s->viewport_width,.h=s->viewport_height};
  if(!bm && s->recording) bm=&viewport;
  if (bm) {
    int limits[4];
    canvas_clip_limits(s, bm, limits);
    for (int y=limits[1]; y<limits[3]; ++y) for (int x=limits[0]; x<limits[2]; ++x)
        if (canvas_clip_contains(s,x+0.5f,y+0.5f)) RETI(1);
  }
  RETI(0);
}

static bool canvas_clip_rect(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  struct canvas_state *s=canvas_state(vm,self);
  if (!s) return false;
  int operation;
  float rect[4];
  if(!canvas_clip_operation(vm,args,nargs,&operation)) return false;
  if (!canvas_rect_args(vm,args,nargs,rect)) return false;
  return canvas_clip_push_rect(vm,self,s,operation,rect,out);
}

static bool canvas_porter_mode(struct dvm *vm,dvm_ref ref,int *mode)
{
  if(!ref) {
    dvm__throw(vm,"java/lang/NullPointerException","mode");
    return false;
  }
  union dvm_value value= {0};
  if(!(dvm_get_field)(vm,ref,"nativeInt","I",&value)) return false;
  if(value.i<0 || value.i>17) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","PorterDuff mode");
    return false;
  }
  *mode=value.i;
  return true;
}
static bool canvas_paint_mode(struct dvm *vm,dvm_ref paint,int *mode)
{
  *mode=3;
  if(!paint) return true;
  union dvm_value xfer= {0};
  (dvm__get_field_from)(vm,paint,dvm_find_class(vm,"android/graphics/Paint"),"xfermode","Landroid/graphics/Xfermode;",&xfer);
  *mode=xfermode_value(vm,xfer.l);
  if(*mode<0 || *mode>28) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Blend mode");
    return false;
  }
  return true;
}

/* saveLayer bounds are an allocation hint, not an extra clip. Keeping device
 * coordinates shared allows every raster primitive to use the same matrices.
 * Only the parent clip is composited; child clips/matrices are already popped. */
struct canvas_layer_rows {
  struct canvas_state *state;
  const struct canvas_save *saved;
  struct rt_bitmap *dst;
  int left, right;
};

/* Draws a row of straight-alpha pixels source-over, after the paint's alpha and
 * colour filter.  `clip` is one byte per `step`, zero outside; NULL for none. */
static void canvas_compose_row(uint32_t *dst,const uint32_t *src,size_t n,unsigned alpha,
                               const struct color_filter_state *filter,uint32_t force,bool opaque,
                               const unsigned char *clip,size_t step)
{
  if(alpha==255 && !filter->active && !force && !clip) {
    canvas_over_row(dst,src,n,opaque);
    return;
  }
  const bool keeps_empty=!force && !color_filter_pixel(filter,0);
  uint32_t part[64],last_in=0,last_out=color_filter_pixel(filter,0);
  for(size_t at=0; at<n; at+=64) {
    const size_t count=n-at<64 ? n-at : 64;
    uint32_t any=0;
    for(size_t i=0; i<count; ++i) any|=part[i]=src[at+i]|force;
    if(!any && keeps_empty && !opaque) continue;
    if(alpha!=255) for(size_t i=0; i<count; ++i)
      part[i]=(part[i]&0xffffffu)|((((part[i]>>24)*alpha+127)/255)<<24);
    if(filter->active) for(size_t i=0; i<count; ++i) {
      if(part[i]!=last_in) last_out=color_filter_pixel(filter,last_in=part[i]);
      part[i]=last_out;
    }
    if(clip) for(size_t i=0; i<count; ++i) if(!clip[(at+i)*step]) part[i]=0;
    canvas_over_row(dst+at,part,count,opaque);
  }
}

static void canvas_composite_layer_rows(void *context, int begin, int end)
{
  const struct canvas_layer_rows *job=context;
  const struct canvas_save *saved=job->saved;
  const bool opaque=!job->dst->has_alpha;
  int limits[4]={job->left,begin,job->right,end};
  const struct canvas_mask_rows clip=canvas_clip_mask_rows(job->state->clip_simple ? NULL : job->state,limits);
  for(int y=limits[1]; y<limits[3]; ++y) {
    size_t row=(size_t)y*job->dst->w;
    const unsigned char *alpha=canvas_clip_mask_row(&clip,y);
    if(saved->mode==3 && !clip.general) {
      canvas_compose_row(job->dst->px+row+limits[0],saved->layer->px+row+limits[0],(size_t)(limits[2]-limits[0]),
                         saved->alpha,&saved->filter,0,opaque,alpha,clip.step);
      continue;
    }
    for(int x=limits[0]; x<limits[2]; ++x) {
      if(alpha && !alpha[(size_t)(x-limits[0])*clip.step]) continue;
      if(clip.general && !canvas_clip_contains(clip.general,x+.5f,y+.5f)) continue;
      size_t at=row+x;
      uint32_t source=saved->layer->px[at];
      if(saved->alpha!=255)
        source=(source&0xffffffu)|((((source>>24)*saved->alpha+127)/255)<<24);
      if(saved->filter.active) source=color_filter_pixel(&saved->filter,source);
      uint32_t *pixel=&job->dst->px[at];
      *pixel=saved->mode==3 ? canvas_src_over(source,*pixel,opaque)
                            : canvas_blend(source,*pixel,saved->mode,255,opaque);
    }
  }
}

static void canvas_restore_layer(struct dvm *vm,dvm_ref self,struct canvas_state *s,struct canvas_save *saved)
{
  struct rt_bitmap *layer=saved->layer;
  s->target=saved->parent;
  /* A layer nothing was drawn on (its generation says so) changes nothing. */
  const bool empty=layer->gen==1 && saved->mode==3 && !color_filter_pixel(&saved->filter,0);
  struct rt_bitmap *dst=empty ? NULL : canvas_bitmap(vm,self);
  if(dst && !dst->recycled) {
    int limits[4];
    canvas_clip_limits(s,dst,limits);
    canvas_prepare_clip(s);
    if(s->clip_simple) {
      /* clip_limits rounds outwards. Test the centres of the boundary
       * pixels once for a rectangular intersection. */
      if(limits[0]+.5f<s->clip_bounds[0]) ++limits[0];
      if(limits[1]+.5f<s->clip_bounds[1]) ++limits[1];
      if(limits[2]-.5f>=s->clip_bounds[2]) --limits[2];
      if(limits[3]-.5f>=s->clip_bounds[3]) --limits[3];
    }
    struct canvas_layer_rows job={s,saved,dst,limits[0],limits[2]};
    canvas_run_rows(vm,canvas_composite_layer_rows,&job,limits,true);
    ++dst->gen;
  }
  canvas_layer_free(layer);
  saved->layer=NULL;
  saved->parent=NULL;
}
static bool canvas_save_layer(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  struct canvas_state *s=canvas_state(vm,self);
  if(!s) return false;
  bool alpha_only=builtin_is("saveLayerAlpha"),rect=builtin_sig(vm)[1]=='L';
  int paint_index=rect ? 1 : 4,plain_count=paint_index+1;
  if(nargs>plain_count && lunaria_app_target_sdk()>=28 && args[nargs-1].i!=31) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Invalid Layer Save Flag - only ALL_SAVE_FLAGS is allowed");
    return false;
  }
  unsigned alpha=255;
  int mode=3;
  struct color_filter_state filter= {0};
  if(alpha_only) alpha=(unsigned)(args[paint_index].i<0 ? 0 : args[paint_index].i>255 ? 255 : args[paint_index].i);
  else if(args[paint_index].l) {
    dvm_ref paint=args[paint_index].l;
    union dvm_value color= {0},ref= {0};
    (dvm__get_field_from)(vm,paint,dvm_find_class(vm,"android/graphics/Paint"),"color","I",&color);
    alpha=color.u>>24;
    (dvm__get_field_from)(vm,paint,dvm_find_class(vm,"android/graphics/Paint"),"colorFilter","Landroid/graphics/ColorFilter;",&ref);
    if(!color_filter_prepare(vm,ref.l,&filter) || !canvas_paint_mode(vm,paint,&mode)) return false;
  }
  struct rt_bitmap *parent=canvas_bitmap(vm,self),*layer=NULL;
  if(parent && !s->recording) {
    if(!bitmap_live(vm,parent)) return false;
    layer=calloc(1,sizeof *layer);
    if(layer) {
      layer->w=parent->w;
      layer->h=parent->h;
      layer->density=parent->density;
      layer->has_alpha=true;
      layer->is_mutable=true;
      layer->config_index=3;
      layer->gen=1;
      layer->px=calloc((size_t)parent->w*parent->h,sizeof *layer->px);
    }
    if(!layer || !layer->px) {
      canvas_layer_free(layer);
      dvm__throw(vm,"java/lang/OutOfMemoryError","Canvas layer");
      return false;
    }
  }
  if(!canvas_push_state(vm,self,s)) {
    canvas_layer_free(layer);
    return false;
  }
  if(layer) {
    struct canvas_save *saved=&s->saved[s->count-1];
    saved->layer=layer;
    saved->parent=s->target;
    saved->alpha=alpha;
    saved->mode=mode;
    saved->filter=filter;
    s->target=layer;
  }
  RETI((int32_t)s->count);
}

/* General path drawing uses a local coverage texture; inverse mapping preserves
 * nonuniform Canvas scaling of stroke widths, joins and caps. */
static uint32_t vector_gradient_sample(const struct vector_gradient *,float,float);
static bool shader_matrix(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  union dvm_value stored= {0};
  if(builtin_name(vm)[0]=='s') {
    if(ARG(0).l) {
      float *source=matrix_values(vm,ARG(0).l);
      if(!source) return false;
      stored.l=dvm_new_array(vm,'F',"F",9);
      if(!stored.l) return false;
      memcpy(dvm_array_data(vm,stored.l),source,9*sizeof(float));
    }
    (dvm_set_field)(vm,self,"localMatrix","[F",stored);
    RETV();
  }
  (dvm_get_field)(vm,self,"localMatrix","[F",&stored);
  float *target=matrix_values(vm,ARG(0).l);
  if(!target) return false;
  if(stored.l) memcpy(target,dvm_array_data(vm,stored.l),9*sizeof(float));
  else mat_identity(target);
  static const float identity[9]= {1,0,0,0,1,0,0,0,1};
  RETI(memcmp(target,identity,sizeof identity)!=0);
}
static void shader_gradient_destroy(void *data) {
  vector_gradient_free(data);
}
/* Installs a gradient's stops and takes ownership of `g`.  The colours are
 * either an int[] with optional positions, or the two ints c0 and c1. */
static bool gradient_init(struct dvm *vm,dvm_ref self,struct vector_gradient *g,int type,int tile,
                          bool array,bool wide,const union dvm_value *colors_in,dvm_ref positions_in)
{
  const uint32_t count=array ? dvm_array_length(vm,colors_in[0].l) : 2;
  if(count<2 || (array && positions_in && dvm_array_length(vm,positions_in)!=count)) {
    free(g);
    dvm__throw(vm,"java/lang/IllegalArgumentException","gradient colors or positions");
    return false;
  }
  g->type=type;
  g->tile=tile;
  const void *colors=array ? dvm_array_data(vm,colors_in[0].l) : NULL;
  const float *positions=positions_in ? dvm_array_data(vm,positions_in) : NULL;
  for(uint32_t i=0; i<count; ++i) {
    /* Two-colour forms hold a long in a slot of its own, so they are one wide each. */
    const uint32_t color=wide ? color_long_to_argb(array ? ((const uint64_t *)colors)[i] : colors_in[i].ju)
                         : array ? ((const uint32_t *)colors)[i] : colors_in[i].u;
    const float position=positions ? positions[i] : (float)i/(float)(count-1);
    if(!vector_gradient_stop(g,color,position)) {
      vector_gradient_free(g);
      dvm__throw(vm,"java/lang/IllegalArgumentException","gradient stop");
      return false;
    }
  }
  struct dvm_object *o=dvm__obj(vm,self);
  if(o->data_destroy) o->data_destroy(o->data);
  o->data=g;
  o->data_destroy=shader_gradient_destroy;
  return true;
}
/* The gradient constructors share a shape: geometry floats, the colours, then
 * (except for a sweep) positions and a tile mode.  `geometry` is how many floats. */
static bool gradient_construct(struct dvm *vm,dvm_ref self,const union dvm_value *args,int geometry,int type)
{
  struct vector_gradient *g=calloc(1,sizeof *g);
  if(!g) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","gradient");
    return false;
  }
  const char *sig=dvm__builtin_method(vm)->sig;
  const bool array=strstr(sig,"[I")!=NULL || strstr(sig,"[J")!=NULL;
  const bool wide=strstr(sig,"[J")!=NULL || strstr(sig,"JJ")!=NULL;
  const bool sweep=type==2;
  /* A long argument takes two slots in a call but one value here. */
  dvm_ref mode=sweep ? 0 : args[geometry+2].l;
  if(!sweep && !mode) {
    free(g);
    dvm__throw(vm,"java/lang/NullPointerException","tile mode");
    return false;
  }
  if(type==0) {
    g->x0=args[0].f;
    g->y0=args[1].f;
    g->x1=args[2].f;
    g->y1=args[3].f;
  } else {
    g->cx=args[0].f;
    g->cy=args[1].f;
    if(type==1) {
      g->radius=args[2].f;
      if(!(g->radius>0)) {
        free(g);
        dvm__throw(vm,"java/lang/IllegalArgumentException","radius must be > 0");
        return false;
      }
    }
  }
  return gradient_init(vm,self,g,type,mode ? path_enum_ordinal(vm,mode) : 0,array,wide,args+geometry,
                       array ? args[geometry+1].l : 0);
}
static bool linear_gradient_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!gradient_construct(vm,self,args,4,0)) return false;
  RETV();
}
static bool radial_gradient_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!gradient_construct(vm,self,args,3,1)) return false;
  RETV();
}
static bool sweep_gradient_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!gradient_construct(vm,self,args,2,2)) return false;
  RETV();
}
static bool bitmap_shader_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l || !ARG(1).l || !ARG(2).l) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","bitmap and tile modes required");
    return false;
  }
  if(!bitmap_live(vm,bitmap_of(vm,ARG(0).l))) return false;
  (dvm_set_field)(vm,self,"bitmap","Landroid/graphics/Bitmap;",ARG(0));
  rt_set_int(vm,self,"tileX",path_enum_ordinal(vm,ARG(1).l));
  rt_set_int(vm,self,"tileY",path_enum_ordinal(vm,ARG(2).l));
  RETV();
}
static const struct rt_field rt_shader_fields[]= {{"localMatrix","[F"},F_END};
static const struct rt_method rt_shader_methods[]= {
  M("setLocalMatrix","(Landroid/graphics/Matrix;)V",shader_matrix),M("getLocalMatrix","(Landroid/graphics/Matrix;)Z",shader_matrix),M_END
};
static const struct rt_method rt_radial_gradient[]= {
  M("<init>","(FFF[I[FLandroid/graphics/Shader$TileMode;)V",radial_gradient_init),
  M("<init>","(FFF[J[FLandroid/graphics/Shader$TileMode;)V",radial_gradient_init),
  M("<init>","(FFFJJLandroid/graphics/Shader$TileMode;)V",radial_gradient_init),
  M("<init>","(FFFIILandroid/graphics/Shader$TileMode;)V",radial_gradient_init),M_END
};
static const struct rt_method rt_sweep_gradient[]= {
  M("<init>","(FF[I[F)V",sweep_gradient_init),M("<init>","(FFII)V",sweep_gradient_init),
  M("<init>","(FF[J[F)V",sweep_gradient_init),M("<init>","(FFJJ)V",sweep_gradient_init),M_END
};
static const struct rt_method rt_linear_gradient[]= {
  M("<init>","(FFFF[I[FLandroid/graphics/Shader$TileMode;)V",linear_gradient_init),
  M("<init>","(FFFF[J[FLandroid/graphics/Shader$TileMode;)V",linear_gradient_init),
  M("<init>","(FFFFJJLandroid/graphics/Shader$TileMode;)V",linear_gradient_init),
  M("<init>","(FFFFIILandroid/graphics/Shader$TileMode;)V",linear_gradient_init),M_END
};
static const struct rt_field rt_bitmap_shader_fields[]= {
  {"bitmap","Landroid/graphics/Bitmap;"},{"tileX","I"},{"tileY","I"},F_END
};
static const struct rt_method rt_bitmap_shader[]= {
  M("<init>","(Landroid/graphics/Bitmap;Landroid/graphics/Shader$TileMode;Landroid/graphics/Shader$TileMode;)V",bitmap_shader_init),M_END
};
static const struct rt_field rt_shader_tile_fields[]= {
  {"CLAMP","Landroid/graphics/Shader$TileMode;"},{"REPEAT","Landroid/graphics/Shader$TileMode;"},{"MIRROR","Landroid/graphics/Shader$TileMode;"},F_END
};
static const struct rt_method rt_shader_tile[]= {
  SM("values","()[Landroid/graphics/Shader$TileMode;",builtin_enum_values),
  SM("valueOf","(Ljava/lang/String;)Landroid/graphics/Shader$TileMode;",builtin_enum_values),M_END
};
struct canvas_shader {
  struct vector_gradient *gradient;
  struct rt_bitmap *bitmap;
  float inverse[9];
  int tile_x,tile_y;
  unsigned alpha;
  struct color_filter_state filter;
};
static bool canvas_shader_prepare(struct dvm *vm,dvm_ref paint,struct canvas_shader *s)
{
  memset(s,0,sizeof *s);
  mat_identity(s->inverse);
  union dvm_value shader= {0},matrix= {0},color= {0},filter= {0};
  (dvm_get_field)(vm,paint,"shader","Landroid/graphics/Shader;",&shader);
  if(!shader.l) return true;
  struct dvm_object *o=dvm__obj(vm,shader.l);
  if(object_is_a(vm,shader.l,"Landroid/graphics/LinearGradient;") ||
     object_is_a(vm,shader.l,"Landroid/graphics/RadialGradient;") ||
     object_is_a(vm,shader.l,"Landroid/graphics/SweepGradient;")) s->gradient=o ? o->data : NULL;
  else if(object_is_a(vm,shader.l,"Landroid/graphics/BitmapShader;")) {
    union dvm_value bitmap= {0};
    (dvm_get_field)(vm,shader.l,"bitmap","Landroid/graphics/Bitmap;",&bitmap);
    s->bitmap=bitmap_of(vm,bitmap.l);
    if(!bitmap_live(vm,s->bitmap)) return false;
    s->tile_x=ui_int(vm,shader.l,"tileX");
    s->tile_y=ui_int(vm,shader.l,"tileY");
  }
  if(!s->gradient && !s->bitmap) {
    dvm__throw(vm,"java/lang/UnsupportedOperationException","Shader implementation");
    return false;
  }
  (dvm_get_field)(vm,shader.l,"localMatrix","[F",&matrix);
  if(matrix.l && !mat_invert(dvm_array_data(vm,matrix.l),s->inverse)) memset(s->inverse,0,sizeof s->inverse);
  (dvm_get_field)(vm,paint,"color","I",&color);
  s->alpha=color.u>>24;
  (dvm_get_field)(vm,paint,"colorFilter","Landroid/graphics/ColorFilter;",&filter);
  return color_filter_prepare(vm,filter.l,&s->filter);
}
static int shader_tile(float value,int extent,int mode)
{
  if(mode==1) {
    value=fmodf(value,(float)extent);
    if(value<0) value+=extent;
  }
  else if(mode==2) {
    value=fmodf(value,(float)extent*2);
    if(value<0)value+=extent*2;
    if(value>=extent)value=extent*2-value;
  }
  return (int)fmaxf(0,fminf((float)extent-1,floorf(value)));
}
static uint32_t canvas_shader_sample(const struct canvas_shader *s,float x,float y,uint32_t solid)
{
  if(!s->gradient && !s->bitmap) return solid;
  float u,v;
  mat_map(s->inverse,x,y,&u,&v);
  if(!isfinite(u) || !isfinite(v)) return 0;
  uint32_t color=s->gradient ? vector_gradient_sample(s->gradient,u,v) :
                 s->bitmap->px[(size_t)shader_tile(v,s->bitmap->h,s->tile_y)*s->bitmap->w+shader_tile(u,s->bitmap->w,s->tile_x)];
  color=(color&0xffffffu)|((((color>>24)*s->alpha+127)/255)<<24);
  return color_filter_pixel(&s->filter,color);
}

/* Coverage masks of recently drawn paths.  A screen of rounded thumbnails
 * redraws the same few rounded rectangles every frame (each a DST_IN mask over
 * its image), and rasterising one costs more than blending it.  Keyed by the
 * path's geometry and every rasterisation parameter; evicts least recently
 * used, bounded in bytes.  Drawing runs under the interpreter lock, so the
 * cache needs none of its own. */
struct mask_cache_entry {
  uint64_t key[2];
  unsigned char *pixels;
  size_t bytes;
  uint64_t used;
  int extent[4];
  bool extent_valid;
};
#define MASK_CACHE_ENTRIES 96
#define MASK_CACHE_BYTES (32u<<20)
#define MASK_CACHE_MAX_ENTRY (4u<<20)
static struct mask_cache_entry g_mask_cache[MASK_CACHE_ENTRIES];
static size_t g_mask_cache_bytes;
static uint64_t g_mask_cache_tick;

static void mask_hash(uint64_t h[2],const void *data,size_t n)
{
  const unsigned char *p=data;
  for(size_t i=0; i<n; ++i) {
    h[0]=(h[0]^p[i])*UINT64_C(1099511628211);
    h[1]=(h[1]+p[i]+1)*UINT64_C(0x9e3779b97f4a7c15);
    h[1]^=h[1]>>29;
  }
}

static void canvas_mask_extent(const unsigned char *pixels,int w,int h,int extent[4])
{
  extent[0]=w;extent[1]=h;extent[2]=extent[3]=0;
  for (int y=0;y<h;++y) for (int x=0;x<w;++x) {
    if (!pixels[4*((size_t)y*w+x)+3]) continue;
    if (x<extent[0]) extent[0]=x;
    if (y<extent[1]) extent[1]=y;
    if (x+1>extent[2]) extent[2]=x+1;
    if (y+1>extent[3]) extent[3]=y+1;
  }
}

/* Like luna_path_mask(); *cached tells the caller whether the result is the
 * cache's (do not free) or its own. */
static unsigned char *canvas_mask_cached(const luna_path *path,int w,int h,const float matrix[9],
    int style,float stroke,int cap,int join,float miter,bool aa,bool *cached,uint64_t out_key[2],int extent[4])
{
  uint64_t key[2]= {UINT64_C(14695981039346656037),UINT64_C(0x1234567)};
  const int params[]= {w,h,style,cap,join,aa,path->fill};
  mask_hash(key,params,sizeof params);
  mask_hash(key,matrix,9*sizeof(float));
  mask_hash(key,&stroke,sizeof stroke);
  mask_hash(key,&miter,sizeof miter);
  for(const NSVGpath *n=path->first; n; n=n->next) {
    mask_hash(key,&n->npts,sizeof n->npts);
    mask_hash(key,&n->closed,sizeof n->closed);
    if(n->pts) mask_hash(key,n->pts,(size_t)n->npts*2*sizeof(float));
  }
  if (out_key) memcpy(out_key,key,sizeof key);
  const size_t bytes=(size_t)w*(size_t)h*4u;
  *cached=false;
  for(int i=0; i<MASK_CACHE_ENTRIES; ++i) {
    struct mask_cache_entry *e=&g_mask_cache[i];
    if(e->pixels && e->key[0]==key[0] && e->key[1]==key[1] && e->bytes==bytes) {
      e->used=++g_mask_cache_tick;
      *cached=true;
      if (extent) {
        if (!e->extent_valid) {
          canvas_mask_extent(e->pixels,w,h,e->extent);
          e->extent_valid=true;
        }
        memcpy(extent,e->extent,sizeof e->extent);
      }
      return e->pixels;
    }
  }
  unsigned char *pixels=luna_path_mask(path,w,h,matrix,style,stroke,cap,join,miter,aa);
  if (pixels && extent) canvas_mask_extent(pixels,w,h,extent);
  if(!pixels || bytes>MASK_CACHE_MAX_ENTRY) return pixels;
  /* Make room: least recently used first, until the entry and the byte budget fit. */
  for(;;) {
    struct mask_cache_entry *victim=NULL;
    bool slot=false;
    for(int i=0; i<MASK_CACHE_ENTRIES; ++i) {
      struct mask_cache_entry *e=&g_mask_cache[i];
      if(!e->pixels) {
        slot=true;
        if(g_mask_cache_bytes+bytes<=MASK_CACHE_BYTES) {
          victim=e;
          break;
        }
      }
      else if(!victim || e->used<victim->used) victim=e;
    }
    if(!victim) return pixels;
    if(victim->pixels) {
      g_mask_cache_bytes-=victim->bytes;
      free(victim->pixels);
      victim->pixels=NULL;
      if(g_mask_cache_bytes+bytes>MASK_CACHE_BYTES) continue;
    }
    (void)slot;
    victim->key[0]=key[0];
    victim->key[1]=key[1];
    victim->pixels=pixels;
    victim->extent_valid=extent!=NULL;
    if (extent) memcpy(victim->extent,extent,sizeof victim->extent);
    victim->bytes=bytes;
    victim->used=++g_mask_cache_tick;
    g_mask_cache_bytes+=bytes;
    *cached=true;
    return pixels;
  }
}

static uint32_t gd_sample(const uint32_t *,uint32_t,const float *,float,uint32_t);

/* A linear gradient's colour is a function of one number, so a fill samples a
 * table of the finished colours (stops, paint alpha and colour filter already
 * applied) instead of walking the stops and blending them for every pixel. */
#define GRADIENT_LUT 512
struct canvas_gradient_lut {
  float dx,dy,length;
  uint32_t colors[GRADIENT_LUT];
};

static void gradient_lut_build(const struct canvas_shader *s,struct canvas_gradient_lut *lut)
{
  const struct vector_gradient *g=s->gradient;
  lut->dx=g->x1-g->x0;
  lut->dy=g->y1-g->y0;
  lut->length=lut->dx*lut->dx+lut->dy*lut->dy;
  for(int i=0; i<GRADIENT_LUT; ++i) {
    uint32_t c=gd_sample(g->colors,(uint32_t)g->count,g->positions,(float)i/(GRADIENT_LUT-1),0);
    c=(c&0xffffffu)|((((c>>24)*s->alpha+127)/255)<<24);
    lut->colors[i]=color_filter_pixel(&s->filter,c);
  }
}
static inline uint32_t gradient_lut_sample(const struct canvas_shader *s,
                                           const struct canvas_gradient_lut *lut,float x,float y)
{
  float u,v;
  mat_map(s->inverse,x,y,&u,&v);
  if(!isfinite(u) || !isfinite(v)) return 0;
  const struct vector_gradient *g=s->gradient;
  float t=lut->length>0 ? ((u-g->x0)*lut->dx+(v-g->y0)*lut->dy)/lut->length : 1;
  if(g->tile==1) t-=floorf(t);
  else if(g->tile==2) {
    t=fmodf(t,2);
    if(t<0) t+=2;
    if(t>1) t=2-t;
  }
  /* Match fmaxf(0,fminf(1,t)) including the upper stop for NaN. */
  if(!(t<1)) return lut->colors[GRADIENT_LUT-1];
  if(t<=0) return lut->colors[0];
  return lut->colors[(int)(t*(GRADIENT_LUT-1)+.5f)];
}

struct canvas_mask_column {
  int left, right;
  float fraction;
};

/* Coverage texels describe pixel areas, whose centres are at n + .5. */
static inline struct canvas_mask_column canvas_mask_column(int width, float u)
{
  const float x = u - .5f;
  const int ix = (int)floorf(x);
  return (struct canvas_mask_column) {
    .left = ix >= 0 && ix < width ? ix : -1,
    .right = ix + 1 >= 0 && ix + 1 < width ? ix + 1 : -1,
    .fraction = x - ix
  };
}

static inline unsigned canvas_mask_sample_row(const unsigned char *top, const unsigned char *bottom,
                                              struct canvas_mask_column column, float fy)
{
  const int left = column.left, right = column.right;
  const float fx = column.fraction;
  const unsigned a = top && left >= 0 ? top[4 * (size_t)left + 3] : 0;
  /* On a texel centre (integer translation at unit scale) the neighbours weigh nothing. */
  if (fx==0.0f && fy==0.0f) return a;
  const unsigned b = top && right >= 0 ? top[4 * (size_t)right + 3] : 0;
  const unsigned c = bottom && left >= 0 ? bottom[4 * (size_t)left + 3] : 0;
  const unsigned d = bottom && right >= 0 ? bottom[4 * (size_t)right + 3] : 0;
  if (a==b && a==c && a==d) return a;
  return (unsigned)lroundf((a+(b-(float)a)*fx)*(1-fy)+(c+(d-(float)c)*fx)*fy);
}

static inline const unsigned char *canvas_mask_row(const unsigned char *mask, int width, int height, int y)
{
  return y >= 0 && y < height ? mask + 4 * (size_t)y * width : NULL;
}

static inline unsigned canvas_mask_sample(const unsigned char *mask,int width,int height,float u,float v)
{
  const float y = v - .5f;
  const int iy = (int)floorf(y);
  return canvas_mask_sample_row(canvas_mask_row(mask, width, height, iy),
                               canvas_mask_row(mask, width, height, iy + 1),
                               canvas_mask_column(width, u), y - iy);
}

struct canvas_path_rows {
  struct canvas_state *state;
  struct rt_bitmap *dst;
  struct canvas_shader shader;
  const float *inverse, *bounds;
  const unsigned char *mask;
  const struct canvas_gradient_lut *lut;
  const struct canvas_mask_column *columns;
  int limits[4], width, height, mode;
  float scale, gradient_x;
  uint32_t color;
  bool device_coverage, solid, use_lut, antialias, gradient_by_row;
};

static inline bool canvas_path_axis(const float *inverse)
{
  return inverse[1]==0.0f && inverse[3]==0.0f && inverse[6]==0.0f &&
         inverse[7]==0.0f && inverse[8]==1.0f;
}

/* For a vertical gradient with separable transforms, the horizontal term
 * is zero. Check both ends before treating it as constant: subtracting the
 * gradient origin must be finite even at the far end of the fill. */
static bool canvas_path_row_gradient(const struct canvas_shader *shader,const struct canvas_gradient_lut *lut,
                                     const float inverse[9],const int limits[4],float *first_x)
{
  if (lut->dx!=0 || shader->gradient->tile!=0 || !canvas_path_axis(shader->inverse)) return false;
  const float first=inverse[0]*(limits[0]+.5f)+inverse[1]*0.0f+inverse[2];
  const float last=inverse[0]*((limits[2]-1)+.5f)+inverse[1]*0.0f+inverse[2];
  if (!isfinite(first) || !isfinite(last)) return false;
  float u0,u1,v;
  mat_map(shader->inverse,first,0,&u0,&v);
  mat_map(shader->inverse,last,0,&u1,&v);
  if (!isfinite(u0-shader->gradient->x0) || !isfinite(u1-shader->gradient->x0)) return false;
  *first_x=first;
  return true;
}

struct canvas_run {
  int end;
  unsigned coverage;
};

/* Paints one colour through a row's coverage runs, inside the clip's mask. */
static void canvas_paint_runs(uint32_t *row,int left,const struct canvas_run *runs,size_t count,
                              const unsigned char *clip,size_t step,uint32_t color,int mode,bool opaque)
{
  int x=left;
  for(size_t i=0; i<count; x=runs[i++].end) {
    if(!runs[i].coverage) continue;
    if(!clip) {
      canvas_blend_run(row+x,(size_t)(runs[i].end-x),color,mode,runs[i].coverage,opaque);
      continue;
    }
    for(int from=x; from<runs[i].end; ) {
      if(!clip[(size_t)(from-left)*step]) {
        ++from;
        continue;
      }
      int to=from+1;
      while(to<runs[i].end && clip[(size_t)(to-left)*step]) ++to;
      canvas_blend_run(row+from,(size_t)(to-from),color,mode,runs[i].coverage,opaque);
      from=to;
    }
  }
}

static bool canvas_same_mask_row(const unsigned char *a,const unsigned char *b,int width)
{
  return a==b || (a && b && !memcmp(a,b,4*(size_t)width));
}

static void canvas_path_rows_draw(void *context, int begin, int end)
{
  const struct canvas_path_rows *job = context;
  struct canvas_state *state = job->state;
  struct rt_bitmap *dst = job->dst;
  const struct canvas_shader shader = job->shader;
  const float *inverse = job->inverse, *bounds = job->bounds;
  const unsigned char *mask = job->mask;
  const struct canvas_gradient_lut *lut = job->lut;
  const int *limits = job->limits;
  const int width = job->width, height = job->height, mode = job->mode;
  const float scale = job->scale;
  const uint32_t color = job->color;
  const bool device_coverage = job->device_coverage, solid = job->solid, use_lut = job->use_lut;
  const bool gradient_by_row=job->gradient_by_row;
  const bool simple_clip = state->clip_simple, opaque_dst = !dst->has_alpha;
  const float *cb = state->clip_bounds;
  /* Only a scale and a translation: then x does not reach y or the other way
   * round (inverse[1] and [3] are zero, so those terms add an exact zero), the
   * row's y-side is one value, and so is the mask row it reads. */
  const bool axis = canvas_path_axis(inverse);
  const bool interpolate = job->antialias && !device_coverage;
  /* A rectangular clip bounds each row at the same two columns. */
  int x_begin=limits[0],x_end=limits[2];
  if(simple_clip) {
    const float lo=ceilf(cb[0]-.5f),hi=ceilf(cb[2]-.5f);
    if(lo>(float)x_begin) x_begin=lo>=(float)x_end ? x_end : (int)lo;
    if(hi<(float)x_end) x_end=hi<=(float)x_begin ? x_begin : (int)hi;
  }
  int clipped[4]={x_begin,begin,x_end,end};
  const struct canvas_mask_rows clip=canvas_clip_mask_rows(simple_clip ? NULL : state,clipped);
  /* One colour per row and columns that map alike on every row: the row is a
   * few runs of equal coverage, and rows inside a shape share the same runs. */
  struct canvas_run stack_runs[128],*runs=NULL;
  size_t run_count=0;
  const unsigned char *run_mask=NULL,*run_next=NULL;
  float run_fraction=-1;
  if(job->columns && !clip.general && clipped[2]>clipped[0]) {
    const size_t most=(size_t)(clipped[2]-clipped[0]);
    runs=most<=128 ? stack_runs : malloc(most*sizeof *runs);
  }
  for(int y=clipped[1]; y<clipped[3]; ++y) {
    if(simple_clip && !(y+.5f>=cb[1] && y+.5f<cb[3])) continue;
    float row_ly=0, row_fraction=0;
    const unsigned char *row_mask=NULL, *next_mask=NULL;
    if(axis) {
      const float row_y=y+.5f;
      row_ly=inverse[3]*0.0f+inverse[4]*row_y+inverse[5];
      const float row_v=device_coverage ? row_y : row_ly*scale-bounds[1];
      if(!isfinite(row_v) || row_v<0 || row_v>=height) continue;
      if (interpolate) {
        const float offset = row_v - .5f;
        const int row = (int)floorf(offset);
        row_mask = canvas_mask_row(mask, width, height, row);
        next_mask = canvas_mask_row(mask, width, height, row + 1);
        row_fraction = offset - row;
      } else row_mask=mask+4*(size_t)(int)row_v*width;
    }
    const uint32_t row_color=gradient_by_row ? gradient_lut_sample(&shader,lut,job->gradient_x,row_ly) : 0;
    const unsigned char *alpha=canvas_clip_mask_row(&clip,y);
    if(runs) {
      if(!run_count || row_fraction!=run_fraction || !canvas_same_mask_row(row_mask,run_mask,width) ||
         !canvas_same_mask_row(next_mask,run_next,width)) {
        run_count=0;
        for(int x=clipped[0]; x<clipped[2]; ++x) {
          const struct canvas_mask_column column=job->columns[x-limits[0]];
          const unsigned covered=column.left<0 && column.right<0 ? 0 :
              interpolate ? canvas_mask_sample_row(row_mask,next_mask,column,row_fraction) : row_mask[4*(size_t)column.left+3];
          if(!run_count || runs[run_count-1].coverage!=covered) runs[run_count++].coverage=covered;
          runs[run_count-1].end=x+1;
        }
      }
      run_mask=row_mask;
      run_next=next_mask;
      run_fraction=row_fraction;
      canvas_paint_runs(dst->px+(size_t)y*dst->w,clipped[0],runs,run_count,alpha,clip.step,
                        solid ? color : row_color,mode,opaque_dst);
      continue;
    }
    for(int x=clipped[0]; x<clipped[2]; ++x) {
      if(alpha && !alpha[(size_t)(x-clipped[0])*clip.step]) continue;
      if(clip.general && !canvas_clip_contains(clip.general,x+.5f,y+.5f)) continue;
      float lx,ly;
      unsigned coverage;
      if(axis) {
        const float column_x=x+.5f;
        lx=inverse[0]*column_x+inverse[1]*0.0f+inverse[2];
        ly=row_ly;
        const float u=device_coverage ? column_x : lx*scale-bounds[0];
        if(!isfinite(u) || u<0 || u>=width) continue;
        coverage=interpolate ? canvas_mask_sample_row(row_mask,next_mask,canvas_mask_column(width,u),row_fraction)
                             : row_mask[4*(size_t)(int)u+3];
      } else {
        mat_map(inverse,x+.5f,y+.5f,&lx,&ly);
        float u=x+.5f,v=y+.5f;
        if(!device_coverage) {
          u=lx*scale-bounds[0];
          v=ly*scale-bounds[1];
        }
        if(!isfinite(u) || !isfinite(v) || u<0 || v<0 || u>=width || v>=height) continue;
        coverage=interpolate ? canvas_mask_sample(mask,width,height,u,v) : mask[4*((size_t)(int)v*width+(int)u)+3];
      }
      if(!coverage) continue;
      size_t index=(size_t)y*dst->w+x;
      uint32_t sample=solid ? color : gradient_by_row ? row_color : use_lut ? gradient_lut_sample(&shader,lut,lx,ly)
                      : canvas_shader_sample(&shader,lx,ly,color);
      dst->px[index]=canvas_blend(sample,dst->px[index],mode,coverage,opaque_dst);
    }
  }
  if(runs!=stack_runs) free(runs);
}

static bool canvas_path_color(struct dvm *vm,dvm_ref self,const luna_path *path,uint32_t color,
                              int style,float stroke,int cap,int join,float miter,bool aa,
                              dvm_ref paint,union dvm_value *out)
{
  int mode;
  if(!canvas_paint_mode(vm,paint,&mode)) return false;
  struct canvas_shader shader;
  if(!canvas_shader_prepare(vm,paint,&shader)) return false;
  struct rt_bitmap *dst=canvas_bitmap_peek(vm,self);
  if(!dst) RETV();
  if(!bitmap_live(vm,dst)) return false;
  const bool solid=!shader.gradient && !shader.bitmap;
  if(solid && mode==3 && !(color>>24) && dst->has_alpha) RETV();  /* as in canvas_fill_color */
  dst=canvas_bitmap(vm,self);
  struct canvas_state *state=canvas_state(vm,self);
  if(!state) return false;
  float matrix[9],inverse[9];
  canvas_read_matrix(vm,self,matrix);
  if(!mat_invert(matrix,inverse)) RETV();
  int limits[4];
  canvas_clip_limits(state,dst,limits);
  bool inverse_fill=(path->fill&2) && style!=1;
  bool hairline=style && stroke<=0,device_coverage=inverse_fill || hairline;
  float bounds[4],scale=1,margin=0;
  luna_path_bounds(path,bounds);
  if(!inverse_fill && !path->first) RETV();
  scale=fmaxf(hypotf(matrix[0],matrix[3]),hypotf(matrix[1],matrix[4]));
  if(!(scale>0) || !isfinite(scale)) RETV();
  if(hairline) stroke=1;
  if(style) margin=stroke*fmaxf(join==0 ? miter : 1,1)/2;
  int width,height;
  float local[9]= {scale,0,0,0,scale,0,0,0,1};
  if(device_coverage) {
    width=dst->w;
    height=dst->h;
    memcpy(local,matrix,sizeof local);
  }
  else {
    bounds[0]=floorf((bounds[0]-margin)*scale)-1;
    bounds[1]=floorf((bounds[1]-margin)*scale)-1;
    bounds[2]=ceilf((bounds[2]+margin)*scale)+1;
    bounds[3]=ceilf((bounds[3]+margin)*scale)+1;
    if(!isfinite(bounds[0]) || !isfinite(bounds[1]) || !isfinite(bounds[2]) || !isfinite(bounds[3])) RETV();
    double w=(double)bounds[2]-bounds[0],h=(double)bounds[3]-bounds[1];
    if(w<=0 || h<=0) RETV();
    if(w>32768 || h>32768 || w*h>(1<<26)) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","Path coverage");
      return false;
    }
    width=(int)w;
    height=(int)h;
    local[2]=-bounds[0];
    local[5]=-bounds[1];
    /* Bound the device scan for affine transforms. */
    if(matrix[6]==0 && matrix[7]==0 && matrix[8]!=0) {
      float box[4]= {0};
      for(int i=0; i<4; ++i) {
        float x,y;
        mat_map(matrix,bounds[(i&1) ? 2 : 0]/scale,bounds[(i&2) ? 3 : 1]/scale,&x,&y);
        if(!i) {
          box[0]=box[2]=x;
          box[1]=box[3]=y;
        }
        else {
          box[0]=fminf(box[0],x);
          box[1]=fminf(box[1],y);
          box[2]=fmaxf(box[2],x);
          box[3]=fmaxf(box[3],y);
        }
      }
      limits[0]=(int)fmaxf(limits[0],fminf(dst->w,floorf(box[0])));
      limits[1]=(int)fmaxf(limits[1],fminf(dst->h,floorf(box[1])));
      limits[2]=(int)fminf(limits[2],fmaxf(0,ceilf(box[2])));
      limits[3]=(int)fminf(limits[3],fmaxf(0,ceilf(box[3])));
    }
  }
  static int cprof=-1;
  static unsigned long long cn,cpx,cns,cmask;
  static struct timespec clast;
  struct timespec c0;
  if(cprof<0) cprof=getenv("LUNARIA_TRACE_CANVAS")!=NULL;
  if(cprof) clock_gettime(CLOCK_MONOTONIC,&c0);
  if(limits[2]<=limits[0] || limits[3]<=limits[1]) RETV();
  bool mask_cached=false;
  unsigned char *mask=canvas_mask_cached(path,width,height,local,style,
                                         hairline ? 1 : stroke*scale,cap,join,miter,aa,&mask_cached,NULL,NULL);
  if(!mask) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","Path mask");
    return false;
  }
  /* A rectangular clip is a bounds test; only a complex one needs the per-pixel query. */
  canvas_prepare_clip(state);
  struct canvas_gradient_lut lut;
  const bool use_lut=!solid && shader.gradient && !shader.bitmap && shader.gradient->type==0 &&
                     shader.gradient->count>=2 && shader.gradient->colors &&
                     (long)(limits[2]-limits[0])*(limits[3]-limits[1])>=2048;
  if(use_lut) gradient_lut_build(&shader,&lut);
  float gradient_x=0;
  const bool axis=canvas_path_axis(inverse);
  const bool gradient_by_row=use_lut && axis && canvas_path_row_gradient(&shader,&lut,inverse,limits,&gradient_x);
  struct canvas_mask_column *columns=NULL;
  /* An axis-aligned transform maps each device column to the same mask
   * column on every row. Prepare it once, including the bilinear weights. */
  if((solid || gradient_by_row) && axis) {
    columns=malloc((size_t)(limits[2]-limits[0])*sizeof *columns);
    if(columns) for(int x=limits[0]; x<limits[2]; ++x) {
      const float center=x+.5f;
      const float lx=inverse[0]*center+inverse[1]*0.0f+inverse[2];
      const float u=device_coverage ? center : lx*scale-bounds[0];
      struct canvas_mask_column column={.left=-1,.right=-1};
      if(isfinite(u) && u>=0 && u<width) {
        if(aa && !device_coverage) column=canvas_mask_column(width,u);
        else column.left=(int)u;
      }
      columns[x-limits[0]]=column;
    }
  }
  struct canvas_path_rows job = {
    .state=state, .dst=dst, .shader=shader, .inverse=inverse, .bounds=bounds,
    .mask=mask, .lut=&lut, .columns=columns, .width=width, .height=height, .mode=mode, .scale=scale,
    .color=color, .antialias=aa, .device_coverage=device_coverage, .solid=solid, .use_lut=use_lut,
    .gradient_x=gradient_x, .gradient_by_row=gradient_by_row
  };
  memcpy(job.limits, limits, sizeof limits);
  canvas_run_rows(vm, canvas_path_rows_draw, &job, limits, shader.bitmap != dst);
  free(columns);
  if(!mask_cached) free(mask);
  if(cprof) {
    struct timespec c1;
    clock_gettime(CLOCK_MONOTONIC,&c1);
    cns+=(c1.tv_sec-c0.tv_sec)*1000000000ull+(c1.tv_nsec-c0.tv_nsec);
    ++cn;
    cpx+=(unsigned long long)(limits[2]-limits[0])*(limits[3]-limits[1]);
    cmask+=(unsigned long long)width*height;
    if(c1.tv_sec!=clast.tv_sec) {
      fprintf(stderr,"[canvas] %llu paths, %.1f ms, scan %llu px, mask %llu px; last style=%d dev=%d %dx%d clip=%dx%d\n",
              cn,cns/1e6,cpx,cmask,style,device_coverage,width,height,limits[2]-limits[0],limits[3]-limits[1]);
      clast=c1;
      cn=cpx=cns=cmask=0;
    }
  }
  ++dst->gen;
  RETV();
}
static bool canvas_path_paint(struct dvm *vm,dvm_ref self,const luna_path *path,dvm_ref paint,union dvm_value *out)
{
  if(!paint) {
    dvm__throw(vm,"java/lang/NullPointerException","paint");
    return false;
  }
  union dvm_value color= {0},stroke= {0},flags= {0},style= {0},cap= {0},join= {0},miter= {0};

  (void)(dvm_get_field)(vm,paint,"color","I",&color);
  (void)(dvm_get_field)(vm,paint,"strokeWidth","F",&stroke);
  (void)(dvm_get_field)(vm,paint,"flags","I",&flags);
  (void)(dvm_get_field)(vm,paint,"style","Landroid/graphics/Paint$Style;",&style);
  (void)(dvm_get_field)(vm,paint,"strokeCap","Landroid/graphics/Paint$Cap;",&cap);
  (void)(dvm_get_field)(vm,paint,"strokeJoin","Landroid/graphics/Paint$Join;",&join);
  (void)(dvm_get_field)(vm,paint,"strokeMiter","F",&miter);
  if(!paint_filter_color(vm,paint,&color.u)) return false;
  return canvas_path_color(vm,self,path,color.u,style.l ? path_enum_ordinal(vm,style.l) : 0,stroke.f,
                           cap.l ? path_enum_ordinal(vm,cap.l) : 0,join.l ? path_enum_ordinal(vm,join.l) : 0,miter.f>0 ? miter.f : 4,(flags.i&1)!=0,paint,out);
}
static bool canvas_draw_path(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  luna_path *path=path_of(vm,args[0].l);
  if(!path) return false;
  return canvas_path_paint(vm,self,path,args[1].l,out);
}
static bool canvas_round_rect(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  float rect[4];
  int index;
  if(nargs==4) {
    if(!canvas_rect_args(vm,args,1,rect)) return false;
    index=1;
  }
  else {
    for(int i=0; i<4; ++i) rect[i]=args[i].f;
    index=4;
  }
  if(!args[nargs-1].l) {
    dvm__throw(vm,"java/lang/NullPointerException","paint");
    return false;
  }
  float radii[8];
  for(int i=0; i<8; ++i) radii[i]=args[index+(i&1)].f;
  luna_path path= {0};
  bool good=luna_path_round_rect(&path,rect,radii,false);
  if(!good) dvm__throw(vm,"java/lang/OutOfMemoryError","RoundRect geometry");
  else good=canvas_path_paint(vm,self,&path,args[nargs-1].l,out);
  luna_path_clear(&path,true);
  return good;
}
static bool canvas_clip_has_pixels(struct canvas_state *state,struct rt_bitmap *bitmap)
{
  int limits[4];
  canvas_clip_limits(state,bitmap,limits);
  for (int y=limits[1];y<limits[3];++y) for (int x=limits[0];x<limits[2];++x)
    if (canvas_clip_contains(state,x+.5f,y+.5f)) return true;
  return false;
}

static bool canvas_clip_path(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  int operation;
  if(!canvas_clip_operation(vm,args,nargs,&operation)) return false;
  luna_path *path=path_of(vm,ARG(0).l);
  if(!path) return false;
  struct canvas_state *state=canvas_state(vm,self);
  if(!state) return false;
  struct rt_bitmap *bitmap=canvas_bitmap_peek(vm,self);
  struct rt_bitmap viewport= {.w=state->viewport_width,.h=state->viewport_height};
  if(!bitmap && state->recording) bitmap=&viewport;
  if(!bitmap || bitmap->w<=0 || bitmap->h<=0) RETI(0);
  /* A path that is one rectangle clips as a rectangle (Skia's isRect): no mask to rasterise,
   * copy and look up for every pixel of every draw under it. */
  float rect_path[4];
  if(luna_path_as_rect(path,rect_path))
    return canvas_clip_push_rect(vm,self,state,operation,rect_path,out);
  float matrix[9];
  canvas_read_matrix(vm,self,matrix);
  struct canvas_clip clip= {.mask_width=bitmap->w,.mask_height=bitmap->h,
                                                    .operation=operation
  };
  /* The mask only has to cover where the path can be: a rounded thumbnail
   * clips a screenful of pixels the path never touches, and rasterising and
   * scanning the whole bitmap for each one is what made list screens crawl.
   * Anything outside the window reads as outside the clip, which is what an
   * (unfilled-outside) path mask says there anyway.  An inverse fill covers
   * the whole plane and keeps the full-size mask. */
  float shifted[9];
  memcpy(shifted,matrix,sizeof shifted);
  if(!(path->fill&2) && path->first && matrix[6]==0 && matrix[7]==0 && matrix[8]==1) {
    float local[4],box[4]= {0};
    luna_path_bounds(path,local);
    for(int i=0; i<4; ++i) {
      float x,y;
      mat_map(matrix,local[(i&1) ? 2 : 0],local[(i&2) ? 3 : 1],&x,&y);
      if(!i) {
        box[0]=box[2]=x;
        box[1]=box[3]=y;
      }
      else {
        box[0]=fminf(box[0],x);
        box[1]=fminf(box[1],y);
        box[2]=fmaxf(box[2],x);
        box[3]=fmaxf(box[3],y);
      }
    }
    if(isfinite(box[0]) && isfinite(box[1]) && isfinite(box[2]) && isfinite(box[3])) {
      int x0=(int)fmaxf(0,floorf(box[0])-2),y0=(int)fmaxf(0,floorf(box[1])-2);
      int x1=(int)fminf((float)bitmap->w,ceilf(box[2])+2),y1=(int)fminf((float)bitmap->h,ceilf(box[3])+2);
      if(x1<=x0 || y1<=y0) {
        x0=y0=0;  /* nowhere on the bitmap: a 1x1 mask of whatever is at 0,0 */
        x1=y1=1;
      }
      clip.mask_x=x0;
      clip.mask_y=y0;
      clip.mask_width=x1-x0;
      clip.mask_height=y1-y0;
      shifted[2]-=(float)x0;
      shifted[5]-=(float)y0;
    }
  }
  /* The same rounded clips come back every frame, so the mask is rasterised once
   * and the clip takes a copy: the cache may evict its own while this one lives
   * on in the canvas state. */
  bool mask_shared=false;
  int extent[4];
  unsigned char *built=canvas_mask_cached(path,clip.mask_width,clip.mask_height,shifted,0,0,0,0,4,false,&mask_shared,clip.mask_key,extent);
  /* Repeating an intersection adds no restriction. Stop at operations that
   * can expose pixels outside the earlier mask, such as UNION or XOR. */
  if (built && operation==1) for (size_t i=state->clips;i>0;--i) {
    const struct canvas_clip *previous=&state->clip[i-1];
    if (previous->operation!=1) break;
    if (previous->mask && previous->mask_x==clip.mask_x && previous->mask_y==clip.mask_y &&
        previous->mask_width==clip.mask_width && previous->mask_height==clip.mask_height &&
        !memcmp(previous->mask_key,clip.mask_key,sizeof clip.mask_key)) {
      if (!mask_shared) free(built);
      RETI(canvas_clip_has_pixels(state,bitmap));
    }
  }
  if(built && mask_shared) {
    const size_t bytes=(size_t)clip.mask_width*(size_t)clip.mask_height*4u;
    clip.mask=malloc(bytes);
    if(clip.mask) memcpy(clip.mask,built,bytes);
  }
  else clip.mask=built;
  if(!clip.mask) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","Path clip");
    return false;
  }
  if(state->clips==state->clip_capacity) {
    size_t capacity=state->clip_capacity ? state->clip_capacity*2 : 8;
    struct canvas_clip *grown=realloc(state->clip,capacity*sizeof *grown);
    if(!grown) {
      free(clip.mask);
      dvm__throw(vm,"java/lang/OutOfMemoryError","Path clip");
      return false;
    }
    state->clip=grown;
    state->clip_capacity=capacity;
  }
  /* Bounds describe this path's device mask independently of the previous
   * clip: legacy UNION/REPLACE may expose pixels outside the previous clip. */
  int minx=bitmap->w,miny=bitmap->h,maxx=0,maxy=0;
  if (extent[0]<extent[2] && extent[1]<extent[3]) {
    minx=extent[0]+clip.mask_x;miny=extent[1]+clip.mask_y;
    maxx=extent[2]+clip.mask_x;maxy=extent[3]+clip.mask_y;
  }
  clip.bounded=true;
  clip.bounds[0]=minx;
  clip.bounds[1]=miny;
  clip.bounds[2]=maxx;
  clip.bounds[3]=maxy;
  state->clip[state->clips++]=clip;
  state->clip_cache_valid=false;
  state->query_clip_valid=false;
  RETI(canvas_clip_has_pixels(state,bitmap));
}

struct canvas_rect_samples {
  unsigned char outer,inner;
};

static struct canvas_rect_samples canvas_sample_rect_axis(int pixel,float scale,float offset,
                                                         float lo,float hi,float half,bool outline)
{
  struct canvas_rect_samples samples={0};
  for (unsigned i=0;i<4;++i) {
    /* Keep mat_map's intermediate rounding before adding the translation. */
    const float local=(scale*(pixel+(i+.5f)*.25f)+0.0f)+offset;
    if (!isfinite(local)) continue;
    samples.outer+=local>=lo-half && local<hi+half;
    samples.inner+=outline && local>=lo+half && local<hi-half;
  }
  return samples;
}

static bool canvas_fill_axis_rect(struct canvas_state *state,struct rt_bitmap *dst,
                                  const int bounds[4],const float inverse[9],const float rect[4],
                                  float half_x,float half_y,int style,uint32_t color,int mode)
{
  int limits[4]={bounds[0],bounds[1],bounds[2],bounds[3]};
  const struct canvas_mask_rows clip=canvas_clip_mask_rows(state,limits);
  if (limits[2]<=limits[0] || limits[3]<=limits[1]) return true;

  struct canvas_rect_samples stack[1024],*columns=stack;
  const size_t count=(size_t)(limits[2]-limits[0]);
  if (count>sizeof stack/sizeof *stack) {
    columns=malloc(count*sizeof *columns);
    if (!columns) return false;
  }
  /* The 4x4 coverage grid is separable for a scale and translation. The
   * outer and inner counts stay independent when the shape is stroked. */
  const bool outline=style==1,opaque=!dst->has_alpha;
  if (!style) half_x=half_y=0;
  for(int x=limits[0];x<limits[2];++x)
    columns[x-limits[0]]=canvas_sample_rect_axis(x,inverse[0],inverse[2],rect[0],rect[2],half_x,outline);

  for (int y=limits[1];y<limits[3];++y) {
    const struct canvas_rect_samples row=canvas_sample_rect_axis(y,inverse[4],inverse[5],rect[1],rect[3],half_y,outline);
    if (!row.outer) continue;
    const unsigned char *alpha=canvas_clip_mask_row(&clip,y);
    uint32_t *pixels=dst->px+(size_t)y*dst->w;
    for (int x=limits[0];x<limits[2];++x) {
      const size_t i=(size_t)(x-limits[0]);
      if (alpha && !alpha[i*clip.step]) continue;
      if (clip.general && !canvas_clip_contains(clip.general,x+.5f,y+.5f)) continue;
      const struct canvas_rect_samples column=columns[i];
      unsigned covered=row.outer*column.outer-row.inner*column.inner;
      if (covered) pixels[x]=canvas_blend(color,pixels[x],mode,(covered*255+8)/16,opaque);
    }
  }
  if (columns!=stack) free(columns);
  return true;
}

static bool canvas_fill_color(struct dvm *vm,dvm_ref self,const float *rect,
                              uint32_t color,int style,float stroke,bool aa,int mode,
                              union dvm_value *out)
{
  float inverse[9],matrix[9],half_x=stroke*0.5f,half_y=stroke*0.5f;
  if (rect) {
    if (!(rect[0]<rect[2] && rect[1]<rect[3])) RETV();
    canvas_read_matrix(vm,self,matrix);
    if (!mat_invert(matrix,inverse)) RETV();
    if (stroke<=0) {
      half_x=0.5f*hypotf(inverse[0],inverse[1]);
      half_y=0.5f*hypotf(inverse[3],inverse[4]);
    }
  }
  struct rt_bitmap *dst=canvas_bitmap_peek(vm,self);
  if (!dst) RETV();
  if (!bitmap_live(vm,dst)) return false;
  /* Transparent source-over leaves an alpha-bearing bitmap untouched. Keep
   * deferred capture clears pending as well: a later retained replay may be
   * reusable, and an empty capture settles its clear at the end of drawing.
   * Opaque storage still follows the normal alpha-normalising blend path. */
  if (mode==3 && !(color>>24) && dst->has_alpha) RETV();
  dst=canvas_bitmap(vm,self);
  struct canvas_state *state=canvas_state(vm,self);
  if (!state) return false;
  int limits[4];
  canvas_clip_limits(state, dst, limits);
  int x0=limits[0],y0=limits[1],x1=limits[2],y1=limits[3];
  bool full_pixels=!rect;
  if (rect && matrix[6]==0 && matrix[7]==0 && matrix[8]!=0) {
    float l=rect[0]-(style ? half_x : 0),r=rect[2]+(style ? half_x : 0);
    float t=rect[1]-(style ? half_y : 0),b=rect[3]+(style ? half_y : 0);
    float px[4],py[4];
    mat_map(matrix,l,t,&px[0],&py[0]);
    mat_map(matrix,r,t,&px[1],&py[1]);
    mat_map(matrix,l,b,&px[2],&py[2]);
    mat_map(matrix,r,b,&px[3],&py[3]);
    float minx=px[0],maxx=px[0],miny=py[0],maxy=py[0];
    bool finite=true;
    for(int i=0; i<4; ++i) {
      finite=finite && isfinite(px[i]) && isfinite(py[i]);
      minx=fminf(minx,px[i]);
      maxx=fmaxf(maxx,px[i]);
      miny=fminf(miny,py[i]);
      maxy=fmaxf(maxy,py[i]);
    }
    if (finite) {
      full_pixels=style==0 && matrix[1]==0 && matrix[3]==0 &&
                  floorf(minx)==minx && floorf(maxx)==maxx &&
                  floorf(miny)==miny && floorf(maxy)==maxy;
      x0=(int)fmaxf(x0,fminf(dst->w,floorf(minx)));
      y0=(int)fmaxf(y0,fminf(dst->h,floorf(miny)));
      x1=(int)fminf(x1,fmaxf(0,ceilf(maxx)));
      y1=(int)fminf(y1,fmaxf(0,ceilf(maxy)));
    }
  }
  canvas_prepare_clip(state);
  if(full_pixels && state->clip_simple) {
    /* Integer-aligned axis rectangles cover complete pixels even with AA.
     * Rectangular clip membership depends on pixel centers, so fractional
     * clips can be resolved once per span rather than once per pixel. */
    x0=(int)fmaxf(x0,fminf(dst->w,ceilf(state->clip_bounds[0]-.5f)));
    y0=(int)fmaxf(y0,fminf(dst->h,ceilf(state->clip_bounds[1]-.5f)));
    x1=(int)fminf(x1,fmaxf(0,ceilf(state->clip_bounds[2]-.5f)));
    y1=(int)fminf(y1,fmaxf(0,ceilf(state->clip_bounds[3]-.5f)));
    bool replace=mode==0 || ((mode==1 || mode==3) && (color>>24)==255);
    uint32_t value=mode==0 ? 0 : color;
    if(!dst->has_alpha) value|=0xff000000u;
    for(int y=y0; y<y1; ++y) {
      uint32_t *row=dst->px+(size_t)y*dst->w;
      if(replace) for(int x=x0; x<x1; ++x) row[x]=value;
      else if(x1>x0) canvas_blend_run(row+x0,(size_t)(x1-x0),color,mode,255,!dst->has_alpha);
    }
    ++dst->gen;
    RETV();
  }
  if(full_pixels) {
    /* Whole pixels inside an axis-aligned rectangle: only the clip varies. */
    for(int y=y0; y<y1; ++y) for(int x=x0; x<x1; ++x) {
        if (!canvas_clip_contains(state,x+0.5f,y+0.5f)) continue;
        size_t i=(size_t)y*dst->w+x;
        dst->px[i]=canvas_blend(color,dst->px[i],mode,255,!dst->has_alpha);
      }
    ++dst->gen;
    RETV();
  }
  if(rect && aa && canvas_path_axis(inverse)) {
    const int bounds[4]={x0,y0,x1,y1};
    if (canvas_fill_axis_rect(state,dst,bounds,inverse,rect,half_x,half_y,style,color,mode)) {
      ++dst->gen;
      RETV();
    }
  }
  for(int y=y0; y<y1; ++y) for(int x=x0; x<x1; ++x) {
      if (!canvas_clip_contains(state,x+0.5f,y+0.5f)) continue;
      unsigned coverage=255;
      if (rect) {
        unsigned covered=0,n=aa ? 4 : 1;
        for(unsigned sy=0; sy<n; ++sy) for(unsigned sx=0; sx<n; ++sx) {
            float lx,ly;
            mat_map(inverse,x+(sx+0.5f)/n,y+(sy+0.5f)/n,&lx,&ly);
            if (!isfinite(lx) || !isfinite(ly)) continue;
            bool fill=lx>=rect[0] && ly>=rect[1] && lx<rect[2] && ly<rect[3];
            bool outer=lx>=rect[0]-half_x && ly>=rect[1]-half_y && lx<rect[2]+half_x && ly<rect[3]+half_y;
            bool inner=lx>=rect[0]+half_x && ly>=rect[1]+half_y && lx<rect[2]-half_x && ly<rect[3]-half_y;
            if (style==0 ? fill : style==1 ? outer && !inner : outer) ++covered;
          }
        if (!covered) continue;
        coverage=(covered*255+n*n/2)/(n*n);
      }
      size_t i=(size_t)y*dst->w+x;
      dst->px[i]=canvas_blend(color,dst->px[i],mode,coverage,!dst->has_alpha);
    }
  ++dst->gen;
  RETV();
}

static bool canvas_fill(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  const char *name=builtin_name(vm);
  bool rect_draw=dvm_streq(name,"drawRect");
  float rect[4]= {0},stroke=0;
  uint32_t color=0;
  int style=0,mode=3;
  bool aa=false;
  if (rect_draw) {
    if (!canvas_rect_args(vm,args,nargs,rect)) return false;
    dvm_ref paint=nargs>=5 ? ARG(4).l : ARG(1).l;
    if (!paint) {
      dvm__throw(vm,"java/lang/NullPointerException","paint");
      return false;
    }
    union dvm_value c= {0};
    (void)(dvm_get_field)(vm,paint,"xfermode","Landroid/graphics/Xfermode;",&c);
    if(!canvas_paint_mode(vm,paint,&mode)) return false;
    (void)(dvm_get_field)(vm,paint,"color","I",&c);
    color=c.u;
    if(!paint_filter_color(vm,paint,&color)) return false;
    (void)(dvm_get_field)(vm,paint,"strokeWidth","F",&c);
    stroke=c.f;
    (void)(dvm_get_field)(vm,paint,"flags","I",&c);
    aa=(c.i&1)!=0;
    (void)(dvm_get_field)(vm,paint,"style","Landroid/graphics/Paint$Style;",&c);
    if (c.l) {
      (void)(dvm_get_field)(vm,c.l,"ordinal","I",&c);
      style=c.i;
    }
    union dvm_value shader= {0};
    (dvm_get_field)(vm,paint,"shader","Landroid/graphics/Shader;",&shader);
    if(shader.l) {
      luna_path path= {0};
      bool good=luna_path_move(&path,rect[0],rect[1]) && luna_path_line(&path,rect[2],rect[1]) &&
                luna_path_line(&path,rect[2],rect[3]) && luna_path_line(&path,rect[0],rect[3]) && luna_path_close(&path);
      if(good) good=canvas_path_color(vm,self,&path,color,style,stroke,0,0,4,aa,paint,out);
      luna_path_clear(&path,true);
      return good;
    }
  } else if (dvm_streq(name,"drawColor")) {
    color=ARG(0).u;
    if(nargs>1 && !canvas_porter_mode(vm,ARG(1).l,&mode)) return false;
  }
  else {
    int offset=dvm_streq(name,"drawRGB") ? 0 : 1;
    color=offset ? (ARG(0).u&255)<<24 : 0xff000000u;
    for(int i=0; i<3; ++i) color|=(args[offset+i].u&255)<<(16-8*i);
  }
  return canvas_fill_color(vm,self,rect_draw ? rect : NULL,color,style,stroke,aa,mode,out);
}

static bool canvas_set_bitmap(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  dvm_ref bitmap = nargs ? ARG(0).l : 0;
  if (!bitmap && nargs && builtin_is("<init>")) {
    dvm__throw(vm, "java/lang/NullPointerException", "bitmap");
    return false;
  }
  if (bitmap) {
    struct rt_bitmap *bm = bitmap_of(vm, bitmap);
    if (!bitmap_live(vm, bm)) return false;
    if (!bm->is_mutable) {
      dvm__throw(vm, "java/lang/IllegalStateException", "Immutable bitmap passed to Canvas");
      return false;
    }
  }
  (void)(dvm_set_field)(vm, self, "bitmap", "Landroid/graphics/Bitmap;", (union dvm_value) {
    .l = bitmap
  });
  (void)(dvm_set_field)(vm, self, "matrix", "Landroid/graphics/Matrix;", (union dvm_value) {
    0
  });
  struct canvas_state *state=canvas_state(vm,self);
  if (!state) return false;
  for(size_t i=0; i<state->clips; ++i) {
    free(state->clip[i].mask);
    state->clip[i].mask=NULL;
  }
  for(size_t i=0; i<state->count; ++i) if(state->saved[i].layer) {
      canvas_layer_free(state->saved[i].layer);
      state->saved[i].layer=NULL;
    }
  state->target=NULL;
  state->count=state->clips=0;
  state->clip_cache_valid=false;
  state->query_clip_valid=false;
  RETV();
}

static bool canvas_size(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct canvas_state *state=canvas_state(vm,self);
  if(state && state->recording) {
    const char *name=builtin_name(vm);
    RETI(dvm_streq(name,"getWidth") ? state->viewport_width :
         dvm_streq(name,"getHeight") ? state->viewport_height : 0);
  }
  union dvm_value bitmap = {0};
  (void)(dvm_get_field)(vm, self, "bitmap", "Landroid/graphics/Bitmap;", &bitmap);
  struct rt_bitmap *bm = bitmap_of(vm, bitmap.l);
  const char *name = builtin_name(vm);
  RETI(!bm ? 0 : dvm_streq(name,"getWidth") ? bm->w :
       dvm_streq(name,"getHeight") ? bm->h : bm->density);
}

static bool canvas_matrix(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs, union dvm_value *out)
{
  union dvm_value value = {0};
  (void)(dvm_get_field)(vm, self, "matrix", "Landroid/graphics/Matrix;", &value);
  bool setting = builtin_is("setMatrix");
  dvm_ref src = setting ? ARG(0).l : value.l;
  float data[9] = {1,0,0,0,1,0,0,0,1};
  if (src) {
    float *m = matrix_values(vm, src);
    if (!m) return false;
    memcpy(data, m, sizeof data);
  }
  dvm_ref dst = !setting && nargs ? ARG(0).l :
                dvm_new_object(vm, dvm_find_class(vm, "android/graphics/Matrix"));
  if (!dst) {
    dvm__throw(vm, "java/lang/NullPointerException", "matrix");
    return false;
  }
  float *m = matrix_values(vm, dst);
  if (!m) return false;
  memcpy(m, data, sizeof data);
  if (setting) {
    (void)(dvm_set_field)(vm, self, "matrix", "Landroid/graphics/Matrix;", (union dvm_value) {
      .l = dst
    });
    RETV();
  }
  if (nargs) RETV();
  RETL(dst);
}

static void canvas_sample(const struct rt_bitmap *src, float x, float y,
                          bool filter,const int subset[4], float sample[4])
{
  memset(sample, 0, 4 * sizeof *sample);
  float weights[4] = {1,0,0,0};
  int xs[4], ys[4], count = filter ? 4 : 1;
  if (filter) {
    x -= 0.5f;
    y -= 0.5f;
    int ix = (int)floorf(x), iy = (int)floorf(y);
    float fx = x - ix, fy = y - iy;
    xs[0] = xs[2] = ix;
    xs[1] = xs[3] = ix + 1;
    ys[0] = ys[1] = iy;
    ys[2] = ys[3] = iy + 1;
    weights[0] = (1-fx)*(1-fy);
    weights[1] = fx*(1-fy);
    weights[2] = (1-fx)*fy;
    weights[3] = fx*fy;
    /* At an exact texel centre the other three weights are zero.
     * Reuse the fractions above so subpixel sampling adds no floor calls. */
    if (fx == 0 && fy == 0) count = 1;
  } else {
    xs[0] = (int)floorf(x);
    ys[0] = (int)floorf(y);
  }
  for (int i = 0; i < count; ++i) {
    int ix=xs[i]<subset[0] ? subset[0] : xs[i]>=subset[2] ? subset[2]-1 : xs[i];
    int iy=ys[i]<subset[1] ? subset[1] : ys[i]>=subset[3] ? subset[3]-1 : ys[i];
    uint32_t pixel = src->px[(size_t)iy * src->w + ix];
    float alpha = src->has_alpha ? (float)(pixel >> 24) / 255.f : 1.f;
    sample[3] += alpha * weights[i];
    for (int c = 0; c < 3; ++c)
      sample[c] += (float)((pixel >> (16 - 8*c)) & 255) / 255.f * alpha * weights[i];
  }
}

/* Blend two opaque pixels, weight w/256 on b (0..255), two channels per
 * multiply: each 16-bit lane holds at most 255*256 + 128, so none carries. */
static inline uint32_t blit_lerp(uint32_t a, uint32_t b, unsigned w)
{
  const uint32_t rb = (((a & 0x00ff00ffu) * (256 - w) + (b & 0x00ff00ffu) * w + 0x00800080u) >> 8) & 0x00ff00ffu;
  const uint32_t g  = ((((a >> 8) & 0x00ff00ffu) * (256 - w) + ((b >> 8) & 0x00ff00ffu) * w + 0x00800080u)) & 0x0000ff00u;
  return rb | g;
}

static void canvas_blit_scaled(const struct rt_bitmap *src, struct rt_bitmap *dst,
                               const int subset[4], const float inverse[9],
                               const float clip[4], int x0, int y0, int x1, int y1,
                               bool filter, unsigned paint_alpha,
                               const struct color_filter_state *tint, struct canvas_state *clip_state)
{
  /* Pixel centres inside the clip, and the source rectangle in destination x. */
  /* An unclipped axis has infinite bounds: compare as floats before casting. */
  float edge;
  if ((edge = ceilf(clip[0] - .5f)) > (float)x0) x0 = (int)edge;
  if ((edge = ceilf(clip[2] - .5f)) < (float)x1) x1 = (int)edge;
  if ((edge = ceilf(clip[1] - .5f)) > (float)y0) y0 = (int)edge;
  if ((edge = ceilf(clip[3] - .5f)) < (float)y1) y1 = (int)edge;
  if (x0 >= x1 || y0 >= y1) return;
  const int64_t one = 65536;
  const int64_t du = (int64_t)llroundf(inverse[0] * 65536.f);
  /* The source column and its bilinear weight depend on x alone, so they are
   * worked out once per call rather than once per row. */
  struct blit_col {
    int ix0, ix1;
    unsigned wx;
    bool inside, exact;
  };
  const int cols = x1 - x0;
  struct blit_col stack_cols[1024], *col = cols <= 1024 ? stack_cols : malloc((size_t)cols * sizeof *col);
  if (!col) return;
  {
    int64_t u = (int64_t)llroundf((inverse[0] * (x0 + .5f) + inverse[2] - (filter ? .5f : 0.f)) * 65536.f);
    for (int i = 0; i < cols; ++i, u += du) {
      int64_t centre = filter ? u + 32768 : u;
      struct blit_col *c = &col[i];
      c->inside = centre >= (int64_t)subset[0] * one && centre < (int64_t)subset[2] * one;
      if (!c->inside) continue;
      int ix0 = (int)(u >> 16), ix1 = ix0 + 1;
      c->exact = !filter || !(u & 0xffff);
      c->wx = (unsigned)((u & 0xffff) >> 8);
      c->ix0 = ix0 < subset[0] ? subset[0] : ix0 >= subset[2] ? subset[2] - 1 : ix0;
      c->ix1 = ix1 < subset[0] ? subset[0] : ix1 >= subset[2] ? subset[2] - 1 : ix1;
    }
  }
  const bool src_alpha = src->has_alpha, dst_alpha = dst->has_alpha;
  /* An opaque source filtered bilinearly is separable: each destination row
   * blends two source rows once (vrow), and each pixel then blends two texels
   * of that row, two channels per 32-bit multiply. */
  const bool separable = filter && !src_alpha;
  const bool unit = du == one && col[0].inside && col[cols - 1].inside && col[0].exact;
  uint32_t last_in = 0, last_out = color_filter_pixel(tint, 0);
  uint32_t stack_row[2048], *vrow = stack_row;
  if (separable && src->w > 2048) vrow = malloc((size_t)src->w * sizeof *vrow);
  if (separable && !vrow) {
    if (col != stack_cols) free(col);
    return;
  }
  int clipped[4]={x0,y0,x1,y1};
  const struct canvas_mask_rows mask_clip=canvas_clip_mask_rows(clip_state,clipped);
  for (int y = clipped[1]; y < clipped[3]; ++y) {
    float fy = inverse[4] * (y + .5f) + inverse[5];
    if (!(fy >= subset[1] && fy < subset[3])) continue;
    int64_t v = (int64_t)llroundf((fy - (filter ? .5f : 0.f)) * 65536.f);
    int iy0 = (int)(v >> 16), iy1 = iy0 + 1;
    unsigned wy = (unsigned)((v & 0xffff) >> 8);   /* 0..255 */
    if (!filter) wy = 0;
    iy0 = iy0 < subset[1] ? subset[1] : iy0 >= subset[3] ? subset[3] - 1 : iy0;
    iy1 = iy1 < subset[1] ? subset[1] : iy1 >= subset[3] ? subset[3] - 1 : iy1;
    const uint32_t *r0 = &src->px[(size_t)iy0 * src->w], *r1 = &src->px[(size_t)iy1 * src->w];
    uint32_t *row = &dst->px[(size_t)y * dst->w];
    const unsigned char *alpha=canvas_clip_mask_row(&mask_clip,y);
    if (unit && !wy && !mask_clip.general) {
      /* 1:1: the row as it is, tinted, faded or clipped. */
      canvas_compose_row(row+clipped[0],r0+col[clipped[0]-x0].ix0,(size_t)(clipped[2]-clipped[0]),paint_alpha,tint,
                         src_alpha ? 0 : 0xff000000u,!dst_alpha,alpha,mask_clip.step);
      continue;
    }
    const uint32_t *vr = r0;
    if (separable && wy) {
      for (int ix = subset[0]; ix < subset[2]; ++ix)
        vrow[ix] = blit_lerp(r0[ix], r1[ix], wy);
      vr = vrow;
    }
    for (int x = clipped[0]; x < clipped[2]; ++x) {
      if (alpha && !alpha[(size_t)(x-clipped[0])*mask_clip.step]) continue;
      if (mask_clip.general && !canvas_clip_contains(mask_clip.general,x+.5f,y+.5f)) continue;
      const struct blit_col *c = &col[x - x0];
      if (!c->inside) continue;
      uint32_t s;
      if (separable) {
        s = 0xff000000u | (c->exact ? vr[c->ix0] : blit_lerp(vr[c->ix0], vr[c->ix1], c->wx));
      } else if (c->exact && !wy) {
        uint32_t p = r0[c->ix0];
        s = src_alpha ? p : (p | 0xff000000u);
      } else {
        const unsigned wx = c->wx;
        const unsigned w00 = (256 - wx) * (256 - wy), w10 = wx * (256 - wy),
                                                      w01 = (256 - wx) * wy, w11 = wx * wy;
        const uint32_t p00 = r0[c->ix0], p10 = r0[c->ix1], p01 = r1[c->ix0], p11 = r1[c->ix1];
        if (src_alpha && !((p00 | p10 | p01 | p11) >> 24)) {
          s = 0;
        } else if (!src_alpha) {
          /* Opaque texels: the weights sum to 65536, so no division. */
          unsigned c0 = w00 * ((p00 >> 16) & 255) + w10 * ((p10 >> 16) & 255) +
                        w01 * ((p01 >> 16) & 255) + w11 * ((p11 >> 16) & 255);
          unsigned c1 = w00 * ((p00 >> 8) & 255) + w10 * ((p10 >> 8) & 255) +
                        w01 * ((p01 >> 8) & 255) + w11 * ((p11 >> 8) & 255);
          unsigned c2 = w00 * (p00 & 255) + w10 * (p10 & 255) +
                        w01 * (p01 & 255) + w11 * (p11 & 255);
          s = 0xff000000u | ((c0 + 32768) >> 16) << 16 | ((c1 + 32768) >> 16) << 8 | ((c2 + 32768) >> 16);
        } else if ((p00 & p10 & p01 & p11) >> 24 == 255) {
          /* An ARGB bitmap whose texels here are all opaque (a canvas the
           * game filled itself): no alpha weighting, so no division. */
          s = blit_lerp(blit_lerp(p00, p10, wx), blit_lerp(p01, p11, wx), wy) | 0xff000000u;
        } else {
          unsigned a00 = w00 * (p00 >> 24), a10 = w10 * (p10 >> 24),
                                            a01 = w01 * (p01 >> 24), a11 = w11 * (p11 >> 24);
          unsigned a = a00 + a10 + a01 + a11;
          unsigned c0 = a00 * ((p00 >> 16) & 255) + a10 * ((p10 >> 16) & 255) +
                        a01 * ((p01 >> 16) & 255) + a11 * ((p11 >> 16) & 255);
          unsigned c1 = a00 * ((p00 >> 8) & 255) + a10 * ((p10 >> 8) & 255) +
                        a01 * ((p01 >> 8) & 255) + a11 * ((p11 >> 8) & 255);
          unsigned c2 = a00 * (p00 & 255) + a10 * (p10 & 255) +
                        a01 * (p01 & 255) + a11 * (p11 & 255);
          unsigned alpha = (a + 32768) >> 16;      /* weights sum to 65536 */
          /* Only texels of weight zero may be visible: then a is 0 as well. */
          s = !a ? 0 : (alpha > 255 ? 255u : alpha) << 24 | ((c0 + a / 2) / a) << 16 |
              ((c1 + a / 2) / a) << 8 | ((c2 + a / 2) / a);
        }
      }
      if (paint_alpha != 255) {
        unsigned sa = ((s >> 24) * paint_alpha + 127) / 255;
        s = (s & 0x00ffffffu) | sa << 24;
      }
      if (tint->active) {
        if (s != last_in) last_out = color_filter_pixel(tint, last_in = s);
        s = last_out;
      }
      if (s >> 24) row[x] = canvas_src_over(s, row[x], !dst_alpha);
    }
  }
  if (vrow != stack_row) free(vrow);
  if (col != stack_cols) free(col);
}

/* drawBitmap() in all its forms.  The bitmap is drawn either through a matrix
 * (given as an object, or as nine floats when the caller has only a
 * translation and so has no Matrix to hand) or from a source rectangle into a
 * destination rectangle. */
struct canvas_bitmap_rows {
  struct canvas_state *state;
  const struct rt_bitmap *src;
  struct rt_bitmap *dst;
  const float *inverse;
  const int *subset;
  struct color_filter_state filter_state;
  int x0, x1, mode;
  bool filtered;
  float paint_alpha;
  const float *clip;
  bool scaled;
};
static void canvas_bitmap_rows_draw(void *context, int begin, int end)
{
  const struct canvas_bitmap_rows *job = context;
  if (job->scaled) {
    canvas_blit_scaled(job->src,job->dst,job->subset,job->inverse,job->clip,
                       job->x0,begin,job->x1,end,job->filtered,
                       (unsigned)lroundf(job->paint_alpha*255.f),&job->filter_state,
                       job->state->clip_simple ? NULL : job->state);
    return;
  }
  struct canvas_state *state = job->state;
  const struct rt_bitmap *src = job->src;
  struct rt_bitmap *dst = job->dst;
  const float *inverse = job->inverse;
  const int *subset = job->subset;
  const struct color_filter_state filter_state = job->filter_state;
  const int x0 = job->x0, x1 = job->x1, mode = job->mode;
  const float paint_alpha = job->paint_alpha;
  for (int y=begin; y<end; ++y) for (int x=x0; x<x1; ++x) {
      if (!canvas_clip_contains(state,x+0.5f,y+0.5f)) continue;
      float sx, sy;
      float w = inverse[6]*(x+0.5f) + inverse[7]*(y+0.5f) + inverse[8];
      if (!w) continue;
      mat_map(inverse, x+0.5f, y+0.5f, &sx, &sy);
      if (!isfinite(sx) || !isfinite(sy) || sx < subset[0] || sy < subset[1] || sx >= subset[2] || sy >= subset[3]) continue;
      float sample[4];
      canvas_sample(src, sx, sy, job->filtered, subset, sample);
      for (int i = 0; i < 4; ++i) sample[i] *= paint_alpha;
      if(filter_state.active) {
        uint32_t input=(uint32_t)lroundf(sample[3]*255)<<24;
        if(sample[3]>0)for(int i=0; i<3; ++i)input|=(uint32_t)lroundf(fmaxf(0,fminf(1,sample[i]/sample[3]))*255)<<(16-8*i);
        uint32_t filtered=color_filter_pixel(&filter_state,input);
        sample[3]=(filtered>>24)/255.f;
        for(int i=0; i<3; ++i)sample[i]=((filtered>>(16-8*i))&255)/255.f*sample[3];
      }
      uint32_t *pixel = &dst->px[(size_t)y * dst->w + x], old = *pixel;
      if(mode!=3) {
        uint32_t source=(uint32_t)lroundf(sample[3]*255)<<24;
        if(sample[3]>0) for(int c=0; c<3; ++c)
            source|=(uint32_t)lroundf(fmaxf(0,fminf(1,sample[c]/sample[3]))*255)<<(16-8*c);
        *pixel=canvas_blend(source,old,mode,255,!dst->has_alpha);
        continue;
      }
      float da = dst->has_alpha ? (float)(old >> 24) / 255.f : 1.f;
      float alpha = sample[3] + da*(1-sample[3]);
      uint32_t result = (uint32_t)lroundf(alpha*255.f) << 24;
      for (int c = 0; c < 3; ++c) {
        int shift = 16-8*c;
        float value = sample[c] + (float)((old >> shift) & 255)/255.f * da*(1-sample[3]);
        int channel = alpha > 0 ? (int)lroundf(value/alpha*255.f) : 0;
        if (channel > 255) channel = 255;
        if (channel < 0) channel = 0;
        result |= (uint32_t)channel << shift;
      }
      *pixel = result;
    }
}

static bool canvas_draw_bitmap_with(struct dvm *vm, dvm_ref self, dvm_ref bitmap,
                                    dvm_ref src_rect, dvm_ref dest_rect, dvm_ref matrix,
                                    const float *fixed, dvm_ref paint, bool rectangle,
                                    union dvm_value *out)
{
  if (!bitmap || (rectangle ? !dest_rect : !(matrix || fixed))) {
    dvm__throw(vm, "java/lang/NullPointerException", "bitmap, matrix or destination");
    return false;
  }
  struct rt_bitmap *src = bitmap_of(vm, bitmap);
  if (!bitmap_live(vm, src)) return false;
  int subset[4]= {0,0,src->w,src->h};
  float transform[9]= {1,0,0,0,1,0,0,0,1}, inverse[9];
  const float *m;
  if(rectangle) {
    int bounds[4]= {0,0,src->w,src->h};
    const char *edges[]= {"left","top","right","bottom"};
    if(src_rect) for(int i=0; i<4; ++i) bounds[i]=rt_get_int(vm,src_rect,edges[i]);
    double width=(double)bounds[2]-bounds[0],height=(double)bounds[3]-bounds[1];
    float dest[4];
    union dvm_value one= {.l=dest_rect};
    if(!canvas_rect_args(vm,&one,1,dest)) return false;
    if(width<=0 || height<=0 || !(dest[0]<dest[2] && dest[1]<dest[3])) RETV();
    transform[0]=(float)(((double)dest[2]-dest[0])/width);
    transform[4]=(float)(((double)dest[3]-dest[1])/height);
    transform[2]=dest[0]-bounds[0]*transform[0];
    transform[5]=dest[1]-bounds[1]*transform[4];
    subset[0]=bounds[0]>0 ? bounds[0] : 0;
    subset[1]=bounds[1]>0 ? bounds[1] : 0;
    subset[2]=bounds[2]<src->w ? bounds[2] : src->w;
    subset[3]=bounds[3]<src->h ? bounds[3] : src->h;
    if(subset[0]>=subset[2] || subset[1]>=subset[3]) RETV();
  } else {
    m=fixed ? fixed : matrix_values(vm,matrix);
    if(!m) return false;
    memcpy(transform,m,sizeof transform);
  }
  union dvm_value current = {0};
  (void)(dvm_get_field)(vm, self, "matrix", "Landroid/graphics/Matrix;", &current);
  if (current.l) {
    m = matrix_values(vm, current.l);
    if (!m) return false;
    mat_mul(transform, m, transform);
  }
  struct rt_bitmap *dst = canvas_bitmap(vm,self);
  if (!dst) RETV();
  if (!bitmap_live(vm, dst)) return false;
  if (!mat_invert(transform, inverse)) RETV();
  for (int i = 0; i < 9; ++i) if (!isfinite(inverse[i])) RETV();
  union dvm_value flags = {0}, color = {.u = 0xff000000u}, xfer = {0}, filter= {0};
  if (paint) {
    (void)(dvm_get_field)(vm, paint, "flags", "I", &flags);
    (void)(dvm_get_field)(vm, paint, "color", "I", &color);
    (void)(dvm_get_field)(vm, paint, "xfermode", "Landroid/graphics/Xfermode;", &xfer);
    (void)(dvm_get_field)(vm, paint, "colorFilter", "Landroid/graphics/ColorFilter;", &filter);
  }
  struct color_filter_state filter_state;
  if(!color_filter_prepare(vm,filter.l,&filter_state)) return false;
  int mode;
  if(!canvas_paint_mode(vm,paint,&mode)) return false;
  /* Preserve the input when a Canvas draws its own backing bitmap. */
  struct rt_bitmap snapshot = *src;
  if (src->px == dst->px) {
    size_t bytes = (size_t)src->w * src->h * sizeof *src->px;
    snapshot.px = malloc(bytes);
    if (!snapshot.px) {
      dvm__throw(vm, "java/lang/OutOfMemoryError", "Canvas bitmap snapshot");
      return false;
    }
    memcpy(snapshot.px, src->px, bytes);
    src = &snapshot;
  }
  const float paint_alpha = (float)(color.u >> 24) / 255.f;
  struct canvas_state *state=canvas_state(vm,self);
  if (!state) {
    if(src==&snapshot) free(snapshot.px);
    return false;
  }
  int limits[4];
  canvas_clip_limits(state, dst, limits);
  int x0=limits[0],y0=limits[1],x1=limits[2],y1=limits[3];
  if (transform[6]==0 && transform[7]==0 && transform[8]!=0) {
    float min_x=INFINITY,min_y=INFINITY,max_x=-INFINITY,max_y=-INFINITY;
    bool finite=true;
    for (int i=0; i<4; ++i) {
      float px,py;
      mat_map(transform,(float)subset[(i&1) ? 2 : 0],(float)subset[(i&2) ? 3 : 1],&px,&py);
      finite &= isfinite(px) && isfinite(py);
      min_x=fminf(min_x,px);
      max_x=fmaxf(max_x,px);
      min_y=fminf(min_y,py);
      max_y=fmaxf(max_y,py);
    }
    if (finite) {
      x0=(int)floorf(fmaxf(x0,fminf((float)dst->w,min_x)));
      y0=(int)floorf(fmaxf(y0,fminf((float)dst->h,min_y)));
      x1=(int)ceilf(fminf(x1,fmaxf(0,max_x)));
      y1=(int)ceilf(fminf(y1,fmaxf(0,max_y)));
    }
  }
  /* An image scaled and translated, drawn source-over,
   * needs no per-pixel matrix or float blend: its source row and column are linear
   * in the destination, so they are stepped in 16.16 fixed point and the
   * pixel is blended in integers. Complex clips retain their exact per-pixel
   * membership check. Everything else takes the general loop. */
  canvas_prepare_clip(state);
  const bool scaled = mode==3 &&
      transform[1]==0 && transform[3]==0 && transform[6]==0 && transform[7]==0 && transform[8]==1;
  const float bounds[4] = {(float)x0,(float)y0,(float)x1,(float)y1};
  struct canvas_bitmap_rows job = {
    .state=state, .src=src, .dst=dst, .inverse=inverse, .subset=subset,
    .filter_state=filter_state, .x0=x0, .x1=x1, .mode=mode,
    .filtered=(flags.i & 2) != 0, .paint_alpha=paint_alpha,
    .scaled=scaled, .clip=state->clip_simple ? state->clip_bounds : bounds
  };
  const int scan[4] = {x0,y0,x1,y1};
  canvas_run_rows(vm, canvas_bitmap_rows_draw, &job, scan, true);

  if (src == &snapshot) free(snapshot.px);
  ++dst->gen;
  RETV();
}


static bool canvas_draw_bitmap(struct dvm *vm, dvm_ref self,
                               const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  const bool rectangle=nargs==4;
  return canvas_draw_bitmap_with(vm,self,ARG(0).l,rectangle ? ARG(1).l : 0,
                                 rectangle ? ARG(2).l : 0,rectangle ? 0 : ARG(1).l,
                                 NULL,args[nargs-1].l,rectangle,out);
}

/* A recording canvas (RenderNode, Picture) stores calls instead of drawing. */
static bool canvas_is_accelerated(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  const struct canvas_state *state=canvas_state(vm,self);
  static int enabled=-1;
  if(enabled<0) {
    const char *value=getenv("LUNARIA_HWACC");
    enabled=!(value && !strcmp(value,"0"));      /* LUNARIA_HWACC=0: the software path, for comparing */
  }
  RETI(state && state->accelerated && enabled);
}
bool canvas_is_recording(struct dvm *vm, dvm_ref self)
{
  const struct canvas_state *state=canvas_state(vm,self);
  return state && state->recording;
}

/* drawBitmap(bitmap, left, top, paint): a translation.  No Matrix object is
 * built for it; a screen that redraws hundreds of bitmaps a frame would
 * otherwise allocate one per bitmap. */
bool canvas_draw_bitmap_at(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           union dvm_value *out)
{
  const float shift[9]= {1,0,args[1].f,0,1,args[2].f,0,0,1};
  return canvas_draw_bitmap_with(vm,self,args[0].l,0,0,0,shift,args[3].l,false,out);
}

static unsigned text_mask_sample(const struct luna_text_bitmap *mask,float x,float y,bool aa)
{
  if (!aa) return mask->coverage[(size_t)(int)y*mask->width+(int)x]>=128 ? 255 : 0;
  x-=.5f;
  y-=.5f;
  int ix=(int)floorf(x),iy=(int)floorf(y);
  float fx=x-ix,fy=y-iy,value=0;
  for(int j=0; j<2; ++j) for(int i=0; i<2; ++i) {
      int sx=ix+i,sy=iy+j;
      if(sx>=0 && sy>=0 && sx<mask->width && sy<mask->height)
        value+=mask->coverage[(size_t)sy*mask->width+sx]*(i ? fx : 1-fx)*(j ? fy : 1-fy);
    }
  return (unsigned)lroundf(value);
}

/* Rasterize at the Canvas scale, then inverse-map the glyph's coverage. Font
 * coordinates are relative to the baseline, not to the top of a text box. */
static bool recording_text_run(struct dvm *,dvm_ref,dvm_ref,const struct luna_text_run *,float,float,bool,union dvm_value *);
static bool canvas_text_run(struct dvm *vm,dvm_ref canvas,dvm_ref paint,
                            const struct luna_text_run *run,float x,float baseline,
                            bool apply_align,union dvm_value *out)
{
  struct canvas_state *recording=canvas_state(vm,canvas);
  if(!recording) return false;
  if(recording->recording) return recording_text_run(vm,canvas,paint,run,x,baseline,apply_align,out);
  union dvm_value size= {0},scale= {0},skew= {0},flags= {0},color= {0},align= {0},style= {0},xfer= {0};
  struct rt_bitmap *dst=canvas_bitmap(vm,canvas);
  (void)(dvm_get_field)(vm,paint,"textSize","F",&size);
  (void)(dvm_get_field)(vm,paint,"textScaleX","F",&scale);
  (void)(dvm_get_field)(vm,paint,"textSkewX","F",&skew);
  (void)(dvm_get_field)(vm,paint,"flags","I",&flags);
  (void)(dvm_get_field)(vm,paint,"color","I",&color);
  if(!paint_filter_color(vm,paint,&color.u)) return false;
  (void)(dvm_get_field)(vm,paint,"textAlign","Landroid/graphics/Paint$Align;",&align);
  (void)(dvm_get_field)(vm,paint,"style","Landroid/graphics/Paint$Style;",&style);
  (void)(dvm_get_field)(vm,paint,"xfermode","Landroid/graphics/Xfermode;",&xfer);
  int mode;
  if(!canvas_paint_mode(vm,paint,&mode)) return false;
  if (style.l && path_enum_ordinal(vm,style.l)!=0) {
    dvm__throw(vm,"java/lang/UnsupportedOperationException","Text stroke");
    return false;
  }
  if (!dst || !run->count || !scale.f) RETV();
  if (!bitmap_live(vm,dst)) return false;
  int alignment=apply_align && align.l ? path_enum_ordinal(vm,align.l) : 0;
  if(alignment==1) x-=run->width*scale.f/2;
  else if(alignment==2) x-=run->width*scale.f;
  float current[9],text[9]= {scale.f,skew.f,x,0,1,baseline,0,0,1},transform[9];
  canvas_read_matrix(vm,canvas,current);
  mat_mul(transform,current,text);
  for(int i=0; i<9; ++i) if(!isfinite(transform[i])) RETV();
  float raster_scale=fmaxf(hypotf(transform[0],transform[3]),hypotf(transform[1],transform[4]));
  if(!(raster_scale>0) || !isfinite(raster_scale)) RETV();
  raster_scale=fmaxf(raster_scale,1);
  const float base_raster_scale=fminf(raster_scale,32768/fmaxf(size.f,1));
  struct canvas_state *state=canvas_state(vm,canvas);
  if(!state) return false;
  int limits[4];
  canvas_clip_limits(state,dst,limits);
  for(size_t g=0; g<run->count; ++g) {
    const float pixels = run->glyphs[g].pixel_size > 0 ? run->glyphs[g].pixel_size : size.f;
    const float glyph_scale = pixels==size.f ? base_raster_scale : fminf(raster_scale,32768/fmaxf(pixels,1));
    struct luna_text_bitmap mask= {0};
    if(!luna_overlay_raster_glyph(&run->glyphs[g],pixels*glyph_scale,&mask)) {
      dvm__throw(vm,"java/lang/RuntimeException","Glyph rasterization unavailable");
      return false;
    }
    if(!mask.coverage) continue;
    float local[9]= {1/glyph_scale,0,run->glyphs[g].x+mask.left/glyph_scale,
                     0,1/glyph_scale,run->glyphs[g].y+mask.top/glyph_scale,0,0,1
                    },matrix[9],inverse[9];
    mat_mul(matrix,transform,local);
    if(!mat_invert(matrix,inverse)) {
      luna_overlay_free_glyph(&mask);
      continue;
    }
    int box[4];
    memcpy(box,limits,sizeof box);
    if(matrix[6]==0 && matrix[7]==0 && matrix[8]!=0) {
      float bounds[4]= {INFINITY,INFINITY,-INFINITY,-INFINITY};
      bool finite=true;
      for(int i=0; i<4; ++i) {
        float px,py;
        mat_map(matrix,(i&1) ? mask.width : 0,(i&2) ? mask.height : 0,&px,&py);
        finite &= isfinite(px) && isfinite(py);
        bounds[0]=fminf(bounds[0],px);
        bounds[1]=fminf(bounds[1],py);
        bounds[2]=fmaxf(bounds[2],px);
        bounds[3]=fmaxf(bounds[3],py);
      }
      if(finite) {
        box[0]=(int)fmaxf(box[0],fminf(dst->w,floorf(bounds[0])));
        box[1]=(int)fmaxf(box[1],fminf(dst->h,floorf(bounds[1])));
        box[2]=(int)fminf(box[2],fmaxf(0,ceilf(bounds[2])));
        box[3]=(int)fminf(box[3],fmaxf(0,ceilf(bounds[3])));
      }
    }
    /* Unrotated text at its raster size, the common case: the sample point
     * is a pure translation of the pixel, so the bilinear fractions are
     * constant across a row and no matrix or clip query is needed. */
    canvas_prepare_clip(state);
    if((flags.i&1) && state->clip_simple && matrix[1]==0 && matrix[3]==0 && matrix[6]==0 && matrix[7]==0 &&
        matrix[8]==1 && matrix[0]==1 && matrix[4]==1) {
      const float *cb=state->clip_bounds;
      for(int py=box[1]; py<box[3]; ++py) {
        if(!(py+.5f>=cb[1] && py+.5f<cb[3])) continue;
        const float v=py+.5f-matrix[5];
        if(!(v>=0 && v<mask.height)) continue;
        const float sy=v-.5f;
        const int iy=(int)floorf(sy);
        const float fy=sy-iy;
        for(int px=box[0]; px<box[2]; ++px) {
          if(!(px+.5f>=cb[0] && px+.5f<cb[2])) continue;
          const float u=px+.5f-matrix[2];
          if(!(u>=0 && u<mask.width)) continue;
          const float sx=u-.5f;
          const int ix=(int)floorf(sx);
          const float fx=sx-ix;
          float value=0;
          for(int j=0; j<2; ++j) for(int i=0; i<2; ++i) {
              int tx=ix+i,ty=iy+j;
              if(tx>=0 && ty>=0 && tx<mask.width && ty<mask.height)
                value+=mask.coverage[(size_t)ty*mask.width+tx]*(i ? fx : 1-fx)*(j ? fy : 1-fy);
            }
          unsigned coverage=(unsigned)lroundf(value);
          if(!coverage && dst->has_alpha) continue;
          size_t index=(size_t)py*dst->w+px;
          dst->px[index]=canvas_blend(color.u,dst->px[index],mode,coverage,!dst->has_alpha);
        }
      }
      luna_overlay_free_glyph(&mask);
      continue;
    }
    for(int py=box[1]; py<box[3]; ++py) for(int px=box[0]; px<box[2]; ++px) {
        if(!canvas_clip_contains(state,px+.5f,py+.5f)) continue;
        float u,v;
        mat_map(inverse,px+.5f,py+.5f,&u,&v);
        if(!isfinite(u) || !isfinite(v) || u<0 || v<0 || u>=mask.width || v>=mask.height) continue;
        unsigned coverage=text_mask_sample(&mask,u,v,(flags.i&1)!=0);
        size_t index=(size_t)py*dst->w+px;
        dst->px[index]=canvas_blend(color.u,dst->px[index],mode,coverage,!dst->has_alpha);
      }
    luna_overlay_free_glyph(&mask);
  }
  ++dst->gen;
  RETV();
}

static bool canvas_draw_text_run(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                 int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!args[0].l || !args[8].l) {
    dvm__throw(vm,"java/lang/NullPointerException",!args[0].l ? "text" : "paint");
    return false;
  }
  bool array=builtin_sig(vm)[1]=='[';
  struct rt_text_units text= {0};
  if(!text_read_units(vm,args[0].l,array,"java/lang/NullPointerException",&text)) return false;
  int64_t start=args[1].i,end=array ? start+(int64_t)args[2].i : args[2].i;
  int64_t context_start=args[3].i,context_end=array ? context_start+(int64_t)args[4].i : args[4].i;
  if(context_start<0 || start<context_start || end<start || context_end<end || (uint64_t)context_end>text.length) {
    free(text.owned);
    dvm__throw(vm,"java/lang/IndexOutOfBoundsException","text run or context range");
    return false;
  }
  if(start==end) {
    free(text.owned);
    RETV();
  }
  struct luna_text_run run= {0};
  bool good=paint_shape_context(vm,args[8].l,text.data+context_start,(size_t)(context_end-context_start),
                                (size_t)(start-context_start),(size_t)(end-start),args[7].i ? 2 : 1,&run);
  free(text.owned);
  if(good) good=canvas_text_run(vm,self,args[8].l,&run,args[5].f,args[6].f,true,out);
  free(run.glyphs);
  return good;
}

struct layout_color_span {
  int start, end;
  dvm_ref span;
};

static int layout_glyph_offset(const struct textview_line *line, size_t glyph, int line_offset)
{
  size_t cluster = line->run.glyphs[glyph].cluster;
  if (line->ellipsis_count && cluster > line->ellipsis_start) cluster += line->ellipsis_count - 1;
  return line_offset + (int)cluster;
}

static bool layout_draw_line(struct dvm *vm, dvm_ref canvas, struct dvm_method *draw,
                             const struct textview_layout *layout, const struct textview_line *line,
                             float x, float baseline, union dvm_value *out)
{
  bool native = !draw || draw->builtin == canvas_draw_text_run;
  size_t end = line->shaped_end;
  const struct luna_text_run *run = &line->run;
  if (!run->count) RETV();

  dvm_ref spans = 0;
  struct dvm_object *source = dvm__obj(vm, layout->source);
  const int offset = layout->source_start + (int)line->start;
  const int limit = layout->source_start + (int)end;
  if (source && source->kind != DVM_OBJ_STRING &&
      dvm__class_assignable(vm, source->cls, dvm_find_class(vm, "android/text/Spanned")) &&
      !span_recipients(vm, layout->source, offset, limit, "android/text/style/ForegroundColorSpan", &spans))
    return false;
  uint32_t count = dvm_array_length(vm, spans);
  if (!count && (native || !line->has_size_spans)) {
    if (native) return canvas_text_run(vm, canvas, layout->paint, run, x, baseline, false, out);
    union dvm_value input[] = {{.l=layout->draw_units}, {.i=(int)line->start}, {.i=(int)(end-line->start)},
      {.i=(int)line->start}, {.i=(int)(end-line->start)}, {.f=x}, {.f=baseline},
      {.i=line->direction==2}, {.l=layout->paint}};
    return dvm_call(vm, draw, canvas, input, 9, out);
  }

  struct layout_color_span stack[8];
  struct layout_color_span *colors = count <= sizeof stack / sizeof *stack ? stack : calloc(count, sizeof *colors);
  if (!colors) {
    dvm__throw(vm, "java/lang/OutOfMemoryError", "Text color spans");
    return false;
  }
  if (spans) dvm_pin(vm, spans);
  bool good = true;
  unsigned used = 0;
  for (uint32_t i = 0; good && i < count; ++i) {
    union dvm_value span = {.l=((dvm_ref *)dvm_array_data(vm, spans))[i]}, start = {0}, stop = {0};
    good = am_vcall(vm, layout->source, "getSpanStart", "(Ljava/lang/Object;)I", &span, 1, &start) &&
           am_vcall(vm, layout->source, "getSpanEnd", "(Ljava/lang/Object;)I", &span, 1, &stop);
    if (good && start.i < stop.i && start.i < limit && stop.i > offset) {
      colors[used++] = (struct layout_color_span){start.i, stop.i, span.l};
    }
  }
  dvm_ref work_paint = 0;
  float advance = 0;
  for (size_t first = 0; good && first < run->count;) {
    const int position = layout_glyph_offset(line, first, offset);
    int from = offset, to = limit;
    dvm_ref paint = layout->paint;
    for (unsigned i = 0; good && i < used; ++i) {
      const struct layout_color_span *color = &colors[i];
      if (color->end <= position) {
        if (from < color->end) from = color->end;
      } else if (color->start > position) {
        if (to > color->start) to = color->start;
      } else {
        if (from < color->start) from = color->start;
        if (to > color->end) to = color->end;
        if (!work_paint) {
          work_paint = dvm_new_object(vm, dvm_find_class(vm, "android/text/TextPaint"));
          if (!work_paint) {
            good = false;
            break;
          }
          dvm_pin(vm, work_paint);
        }
        if (paint != work_paint) {
          paint = work_paint;
          good = paint_state(vm, paint, layout->paint);
        }
        union dvm_value arg = {.l=paint};
        if (good) good = am_vcall(vm, color->span, "updateDrawState", "(Landroid/text/TextPaint;)V", &arg, 1, out);
      }
    }
    size_t last = first + 1;
    while (last < run->count) {
      int next = layout_glyph_offset(line, last, offset);
      if (next < from || next >= to || (!native && run->glyphs[last].pixel_size != run->glyphs[first].pixel_size)) break;
      ++last;
    }
    if (good && native) {
      struct luna_text_run group = *run;
      group.glyphs += first;
      group.count = last - first;
      good = canvas_text_run(vm, canvas, paint, &group, x, baseline, false, out);
    } else if (good) {
      if (line->has_size_spans) {
        if (!work_paint) {
          work_paint = dvm_new_object(vm, dvm_find_class(vm, "android/text/TextPaint"));
          if (work_paint) dvm_pin(vm, work_paint);
        }
        good = work_paint && (paint == work_paint || paint_state(vm, work_paint, paint));
        paint = work_paint;
        union dvm_value pixels={.f=run->glyphs[first].pixel_size};
        if (!pixels.f) (void)(dvm_get_field)(vm, layout->paint, "textSize", "F", &pixels);
        if (good) good = (dvm_set_field)(vm, paint, "textSize", "F", pixels);
        if (line->direction == 2) {
          if (first) to = layout_glyph_offset(line, first-1, offset);
          if (last < run->count) from = layout_glyph_offset(line, last, offset)+1;
        } else {
          if (first) from = position;
          if (last < run->count) to = layout_glyph_offset(line, last, offset);
        }
      }
      union dvm_value input[] = {{.l=layout->draw_units}, {.i=from-layout->source_start}, {.i=to-from},
        {.i=(int)line->start}, {.i=(int)(end-line->start)}, {.f=x+advance*layout->scale}, {.f=baseline},
        {.i=line->direction==2}, {.l=paint}};
      if (good) good = dvm_call(vm, draw, canvas, input, 9, out);
      for (size_t i = first; i < last; ++i) advance += run->glyphs[i].advance;
    }
    first = last;
  }
  if (work_paint) dvm_unpin(vm, work_paint);
  if (spans) dvm_unpin(vm, spans);
  if (colors != stack) free(colors);
  return good;
}

static bool layout_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","canvas");
    return false;
  }
  struct textview_layout *layout=layout_data(vm,self);
  if(!layout) {
    dvm__throw(vm,"java/lang/IllegalStateException","uninitialized Layout");
    return false;
  }
  if (nargs == 4 && args[1].l) {
    if (!args[2].l) {
      dvm__throw(vm, "java/lang/NullPointerException", "highlight paint");
      return false;
    }
    const dvm_ref canvas = args[0].l;
    union dvm_value saved = {0}, unused = {0};
    const bool translated = args[3].i != 0;
    if (translated && !am_vcall(vm, canvas, "save", "()I", NULL, 0, &saved))
      return false;
    union dvm_value offset[] = {{.f = 0}, {.f = (float)args[3].i}};
    bool good = (!translated || am_vcall(vm, canvas, "translate", "(FF)V", offset, 2, &unused)) &&
      am_vcall(vm, canvas, "drawPath", "(Landroid/graphics/Path;Landroid/graphics/Paint;)V",
               args + 1, 2, &unused);
    if (translated) {
      dvm_ref raised = dvm_exception(vm);
      if (raised) {
        dvm_pin(vm, raised);
        dvm_clear_exception(vm);
      }
      good = am_vcall(vm, canvas, "restoreToCount", "(I)V", &saved, 1, &unused) && good;
      if (raised) {
        vm->exception = raised;
        dvm_unpin(vm, raised);
      }
    }
    if (!good) return false;
  }
  struct dvm_class *cls=dvm_object_class(vm,args[0].l);
  struct dvm_method *draw=cls ? dvm_find_method(vm,cls,"drawTextRun","([CIIIIFFZLandroid/graphics/Paint;)V") : NULL;
  if(!draw) {
    dvm__throw(vm,"java/lang/NoSuchMethodError","Canvas.drawTextRun");
    return false;
  }
  bool native=draw->builtin==canvas_draw_text_run;
  if(!native && !layout->draw_units) {
    if(layout->text.length>INT_MAX) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","Layout text");
      return false;
    }
    layout->draw_units=dvm_new_array(vm,'C',NULL,(uint32_t)layout->text.length);
    if(!layout->draw_units || !(dvm_set_field)(vm,self,"drawUnits","[C",
        (union dvm_value){.l=layout->draw_units})) return false;
    uint16_t *units = dvm_array_data(vm, layout->draw_units);
    if(layout->text.length) memcpy(units,layout->text.data,layout->text.length*sizeof *units);
    for (size_t i = 0; i < layout->count; ++i) {
      const struct textview_line *line = &layout->lines[i];
      if (!line->ellipsis_count) continue;
      const size_t start = line->start + line->ellipsis_start;
      units[start] = 0x2026;
      for (size_t j = 1; j < line->ellipsis_count; ++j) units[start+j] = 0xfeff;
    }
  }
  for(size_t i=0; i<layout->count; ++i) {
    struct textview_line *line=&layout->lines[i];
    float origin=line->left;
    if (line->direction==2) origin-=(line->run.width-line->visible_width)*layout->scale;
    if (!layout_draw_line(vm, args[0].l, draw, layout, line, origin, line->baseline, out)) return false;
  }
  RETV();
}

static bool canvas_draw_text(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                             int nargs,union dvm_value *out)
{
  bool array=builtin_sig(vm)[1]=='[',ranged=nargs==6;
  int position=ranged ? 3 : 1;
  dvm_ref paint=ARG(position+2).l;
  if(!paint) {
    dvm__throw(vm,"java/lang/NullPointerException","paint");
    return false;
  }
  struct rt_text_units text;
  if(!text_read_units(vm,ARG(0).l,array,"java/lang/NullPointerException",&text)) return false;
  int64_t start=ranged ? ARG(1).i : 0;
  int64_t end=ranged ? (array ? start+(int64_t)ARG(2).i : ARG(2).i) : (int64_t)text.length;
  if(start<0 || end<start || (uint64_t)end>text.length) {
    free(text.owned);
    dvm__throw(vm,"java/lang/IndexOutOfBoundsException","text range");
    return false;
  }
  if(start==end) {
    free(text.owned);
    RETV();
  }
  struct luna_text_run run= {0};
  bool good=paint_shape_units(vm,paint,text.data+start,(size_t)(end-start),&run);
  free(text.owned);
  if(good) good=canvas_text_run(vm,self,paint,&run,ARG(position).f,ARG(position+1).f,true,out);
  free(run.glyphs);
  return good;
}

static bool text_on_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                         int nargs,union dvm_value *out)
{
  (void)nargs;
  dvm_ref canvas=ARG(0).l;
  if(!canvas) {
    dvm__throw(vm,"java/lang/NullPointerException","canvas");
    return false;
  }
  struct textview_layout *layout=textview_current_layout(vm,self);
  if(!layout) return false;
  const struct ui_node *node=ui_node(vm,self);
  int width=node ? node->w : ui_int(vm,self,"right")-ui_int(vm,self,"left");
  int height=node ? node->h : ui_int(vm,self,"bottom")-ui_int(vm,self,"top");
  int32_t pad[4];
  ui_pad(vm,self,pad);
  struct text_compound compound;
  text_compound_get(vm,self,&compound);
  union dvm_value saved_all= {0},ignored_all= {0};
  dvm_ref drawables[4]= {compound.left,compound.top,compound.right,compound.bottom};
  int dws[4]= {compound.left_w,compound.top_w,compound.right_w,compound.bottom_w};
  int dhs[4]= {compound.left_h,compound.top_h,compound.right_h,compound.bottom_h};
  int xs[4],ys[4];
  xs[0]=pad[0]; ys[0]=(height-dhs[0])/2;
  int inner_top=width-pad[0]-pad[2]-dws[1];
  xs[1]=pad[0]+(inner_top>0 ? inner_top/2 : 0); ys[1]=pad[1];
  xs[2]=width-pad[2]-dws[2]; ys[2]=(height-dhs[2])/2;
  int inner_bottom=width-pad[0]-pad[2]-dws[3];
  xs[3]=pad[0]+(inner_bottom>0 ? inner_bottom/2 : 0); ys[3]=height-pad[3]-dhs[3];
  for(int side=0; side<4; ++side) {
    dvm_ref drawable=drawables[side];
    if(!drawable) continue;
    int dw=dws[side],dh=dhs[side],x=xs[side],y=ys[side];
    /* A selector drawable shows the view's current state (checked, pressed)
     * only once it has been told it. */
    union dvm_value state= {0};
    if(am_vcall(vm,self,"getDrawableState","()[I",NULL,0,&state) && state.l)
      (void)am_vcall(vm,drawable,"setState","([I)Z",&state,1,&ignored_all);
    union dvm_value bounds[]= {{.i=x},{.i=y},{.i=x+dw},{.i=y+dh}};
    if(!am_vcall(vm,drawable,"setBounds","(IIII)V",bounds,4,&ignored_all) ||
        !am_vcall(vm,drawable,"draw","(Landroid/graphics/Canvas;)V",args,1,&saved_all)) return false;
  }
  pad[0]+=compound.left_inset;
  pad[1]+=compound.top_inset;
  pad[2]+=compound.right_inset;
  pad[3]+=compound.bottom_inset;
  union dvm_value color= {.i=ui_int(vm,self,layout->showing_hint ? "hintTextColor" : "textColor")};
  (void)(dvm_set_field)(vm,layout->paint,"color","I",color);
  int gravity=textview_gravity(vm,self),vertical=gravity&0x70;
  float y=pad[1],available=height-pad[1]-pad[3];
  if(available>layout->height) {
    if(vertical==0x10) y+=floorf((available-layout->height)/2);
    else if(vertical==0x50) y+=available-layout->height;
  }
  union dvm_value saved= {0},ignored= {0};
  if(!am_vcall(vm,canvas,"save","()I",NULL,0,&saved)) return false;
  int sx=ui_int(vm,self,"scrollX"),sy=ui_int(vm,self,"scrollY");
  if(dvm__env("LUNARIA_TRACE_TEXT_CLIP"))
    fprintf(stderr,"[text-clip] %s view=%u size=%dx%d pad=%d,%d,%d,%d layout_lines=%zu text_len=%zu\n",
            dvm_class_name(dvm_object_class(vm,self)),(unsigned)self,width,height,pad[0],pad[1],pad[2],pad[3],layout->count,(size_t)layout->text.length);
  union dvm_value clip[]= {{.i=pad[0]+sx},{.i=pad[1]+sy},{.i=width-pad[2]+sx},{.i=height-pad[3]+sy}};
  bool good=am_vcall(vm,canvas,"clipRect","(IIII)Z",clip,4,&ignored);
  for(size_t i=0; good && i<layout->count; ++i) {
    const struct textview_line *line=&layout->lines[i];
    float x=pad[0]+textview_line_left(line,layout->scale,width-pad[0]-pad[2],gravity);
    if (line->direction==2) x-=(line->run.width-line->visible_width)*layout->scale;
    good=layout_draw_line(vm,canvas,NULL,layout,line,x,y+line->baseline,out);
  }
  dvm_ref raised=vm->exception;
  if(raised) {
    dvm_pin(vm,raised);
    dvm_clear_exception(vm);
  }
  bool restored=am_vcall(vm,canvas,"restoreToCount","(I)V",&saved,1,&ignored);
  if(raised) {
    vm->exception=raised;
    dvm_unpin(vm,raised);
  }
  return good && restored;
}

static bool canvas_solid_rect(struct dvm *vm,dvm_ref canvas,const float rect[4],
                              uint32_t color,union dvm_value *out)
{
  struct canvas_state *state=canvas_state(vm,canvas);
  if (!state || !state->recording)
    return canvas_fill_color(vm,canvas,rect,color,0,0,false,3,out);
  dvm_ref paint=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Paint"));
  if (!paint || !(dvm_set_field)(vm,paint,"color","I",(union dvm_value){.u=color})) return false;
  union dvm_value draw[]={{.f=rect[0]},{.f=rect[1]},{.f=rect[2]},{.f=rect[3]},{.l=paint}};
  return am_vcall(vm,canvas,"drawRect","(FFFFLandroid/graphics/Paint;)V",draw,5,out);
}

static bool color_drawable_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                int nargs,union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","canvas");
    return false;
  }
  union dvm_value filter= {0},bounds= {0},color= {0};
  (void)(dvm_get_field)(vm,self,"colorFilter","Landroid/graphics/ColorFilter;",&filter);
  if (!drawable_get_bounds(vm,self,NULL,0,&bounds)) return false;
  (void)(dvm_get_field)(vm,self,"color","I",&color);
  if (!color_filter_apply(vm,filter.l,color.u,&color.u)) return false;
  float rect[4];
  for (int i=0; i<4; ++i) rect[i]=(float)ui_int(vm,bounds.l,layer_edges[i]);
  return canvas_solid_rect(vm,ARG(0).l,rect,color.u,out);
}

static bool render_node_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (dvm_set_field)(vm,self,"scaleX","F",(union dvm_value) {
    .f=1
  });
  (dvm_set_field)(vm,self,"scaleY","F",(union dvm_value) {
    .f=1
  });
  (dvm_set_field)(vm,self,"clipToBounds","Z",(union dvm_value) {
    .i=1
  });
  (dvm_set_field)(vm,self,"alpha","F",(union dvm_value) {
    .f=1
  });
  RETV();
}

/* android.graphics.Picture: a recording that is replayed with draw().  It is a
 * RenderNode with no transform, so recording and replay are the node's own. */
static const struct rt_field rt_picture_fields[]= {{"node","Landroid/graphics/RenderNode;"},F_END};
static dvm_ref picture_node(struct dvm *vm,dvm_ref self)
{
  union dvm_value node= {0};
  (dvm_get_field)(vm,self,"node","Landroid/graphics/RenderNode;",&node);
  return node.l;
}
static bool picture_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  dvm_ref node=nargs ? picture_node(vm,args[0].l) : 0;
  if(!node) {
    union dvm_value ignored= {0};
    node=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/RenderNode"));
    if(!node || !render_node_init(vm,node,NULL,0,&ignored)) return false;
    (dvm_set_field)(vm,node,"clipToBounds","Z",(union dvm_value) {
      0
    });
  }
  (dvm_set_field)(vm,self,"node","Landroid/graphics/RenderNode;",(union dvm_value) {
    .l=node
  });
  RETV();
}
static bool picture_call(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=builtin_name(vm);
  dvm_ref node=picture_node(vm,self);
  if(!node) {
    dvm__throw(vm,"java/lang/IllegalStateException","Picture is not initialised");
    return false;
  }
  if(dvm_streq(name,"getWidth")) RETI(rt_get_int(vm,node,"right"));
  if(dvm_streq(name,"getHeight")) RETI(rt_get_int(vm,node,"bottom"));
  if(dvm_streq(name,"requiresHardwareAcceleration")) RETI(0);
  if(dvm_streq(name,"beginRecording")) {
    rt_set_int(vm,node,"right",args[0].i);
    rt_set_int(vm,node,"bottom",args[1].i);
    return am_vcall(vm,node,"beginRecording","(II)Landroid/graphics/RecordingCanvas;",args,2,out);
  }
  if(dvm_streq(name,"endRecording")) return am_vcall(vm,node,"endRecording","()V",NULL,0,out);
  if(!args[0].l) {
    dvm__throw(vm,"java/lang/NullPointerException","canvas");
    return false;
  }
  union dvm_value target= {.l=node};
  return am_vcall(vm,args[0].l,"drawRenderNode","(Landroid/graphics/RenderNode;)V",&target,1,out);
}
static const struct rt_method rt_picture[]= {
  M("<init>","()V",picture_init),M("<init>","(Landroid/graphics/Picture;)V",picture_init),
  M("beginRecording","(II)Landroid/graphics/Canvas;",picture_call),M("endRecording","()V",picture_call),
  M("getWidth","()I",picture_call),M("getHeight","()I",picture_call),
  M("requiresHardwareAcceleration","()Z",picture_call),M("draw","(Landroid/graphics/Canvas;)V",picture_call),M_END
};
/* Canvas.drawPicture, with the optional destination rectangle the picture is fitted to. */
static bool canvas_draw_picture(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value ignored= {0},saved= {0};
  if(!args[0].l) {
    dvm__throw(vm,"java/lang/NullPointerException","picture");
    return false;
  }
  if(!am_vcall(vm,self,"save","()I",NULL,0,&saved)) return false;
  bool good=true;
  if(nargs>1 && args[1].l) {
    float l,t,r,b;
    const bool is_float=!strcmp(builtin_sig(vm),"(Landroid/graphics/Picture;Landroid/graphics/RectF;)V");
    union dvm_value v[4]= {{0}};
    union dvm_value iv= {0};
    const char *names[4]= {"left","top","right","bottom"};
    float *dst[4]= {&l,&t,&r,&b};
    for(int i=0; i<4; ++i) {
      if(is_float) {
        (dvm_get_field)(vm,args[1].l,names[i],"F",&v[i]);
        *dst[i]=v[i].f;
      } else {
        (dvm_get_field)(vm,args[1].l,names[i],"I",&iv);
        *dst[i]=(float)iv.i;
      }
    }
    const dvm_ref node=picture_node(vm,args[0].l);
    const float w=node ? (float)rt_get_int(vm,node,"right") : 0.f,h=node ? (float)rt_get_int(vm,node,"bottom") : 0.f;
    union dvm_value move[]= {{.f=l},{.f=t}},scale[]= {{.f=w>0 ? (r-l)/w : 1.f},{.f=h>0 ? (b-t)/h : 1.f}};
    good=am_vcall(vm,self,"translate","(FF)V",move,2,&ignored) &&
         am_vcall(vm,self,"scale","(FF)V",scale,2,&ignored);
  }
  if(good) good=picture_call(vm,args[0].l,&(union dvm_value) {
    .l=self
  },1,&ignored);
  dvm_ref raised=vm->exception;
  if(raised) dvm_clear_exception(vm);
  const bool restored=am_vcall(vm,self,"restoreToCount","(I)V",&saved,1,&ignored);
  if(raised) vm->exception=raised;
  (void)out;
  return good && restored;
}

static const struct rt_field rt_canvas_fields[] = {
  {"bitmap", "Landroid/graphics/Bitmap;"}, {"matrix", "Landroid/graphics/Matrix;"}, F_END
};
static bool canvas_draw_render_node(struct dvm *,dvm_ref,const union dvm_value *,int,union dvm_value *);
static const struct rt_method rt_canvas[] = {
  M("saveLayer", "(Landroid/graphics/RectF;Landroid/graphics/Paint;)I", canvas_save_layer),
  M("saveLayer", "(Landroid/graphics/RectF;Landroid/graphics/Paint;I)I", canvas_save_layer),
  M("saveLayer", "(FFFFLandroid/graphics/Paint;)I", canvas_save_layer),
  M("saveLayer", "(FFFFLandroid/graphics/Paint;I)I", canvas_save_layer),
  M("saveLayerAlpha", "(Landroid/graphics/RectF;I)I", canvas_save_layer),
  M("saveLayerAlpha", "(Landroid/graphics/RectF;II)I", canvas_save_layer),
  M("saveLayerAlpha", "(FFFFI)I", canvas_save_layer),
  M("saveLayerAlpha", "(FFFFII)I", canvas_save_layer),
  M("drawTextRun","([CIIIIFFZLandroid/graphics/Paint;)V",canvas_draw_text_run),
  M("drawTextRun","(Ljava/lang/CharSequence;IIIIFFZLandroid/graphics/Paint;)V",canvas_draw_text_run),
  M("getClipBounds","(Landroid/graphics/Rect;)Z",canvas_get_clip_bounds),
  M("getClipBounds","()Landroid/graphics/Rect;",canvas_get_clip_bounds),
  M("clipRect","(FFFFLandroid/graphics/Region$Op;)Z",canvas_clip_rect),
  M("clipRect","(IIIILandroid/graphics/Region$Op;)Z",canvas_clip_rect),
  M("clipRect","(Landroid/graphics/Rect;Landroid/graphics/Region$Op;)Z",canvas_clip_rect),
  M("clipRect","(Landroid/graphics/RectF;Landroid/graphics/Region$Op;)Z",canvas_clip_rect),
  M("clipPath","(Landroid/graphics/Path;Landroid/graphics/Region$Op;)Z",canvas_clip_path),
  M("drawRoundRect", "(Landroid/graphics/RectF;FFLandroid/graphics/Paint;)V", canvas_round_rect),
  M("drawRoundRect", "(FFFFFFLandroid/graphics/Paint;)V", canvas_round_rect),
  M("drawRenderNode", "(Landroid/graphics/RenderNode;)V", canvas_draw_render_node),
  M("drawPicture","(Landroid/graphics/Picture;)V",canvas_draw_picture),
  M("drawPicture","(Landroid/graphics/Picture;Landroid/graphics/Rect;)V",canvas_draw_picture),
  M("drawPicture","(Landroid/graphics/Picture;Landroid/graphics/RectF;)V",canvas_draw_picture),
  M("drawText","(Ljava/lang/String;FFLandroid/graphics/Paint;)V",canvas_draw_text),
  M("drawText","(Ljava/lang/String;IIFFLandroid/graphics/Paint;)V",canvas_draw_text),
  M("drawText","(Ljava/lang/CharSequence;IIFFLandroid/graphics/Paint;)V",canvas_draw_text),
  M("drawText","([CIIFFLandroid/graphics/Paint;)V",canvas_draw_text),
  M("drawPath","(Landroid/graphics/Path;Landroid/graphics/Paint;)V",canvas_draw_path),
  M("clipPath","(Landroid/graphics/Path;)Z",canvas_clip_path),
  M("clipOutPath","(Landroid/graphics/Path;)Z",canvas_clip_path),
  M("save", "()I", canvas_save_api),
  M("save", "(I)I", canvas_save_api),
  M("getSaveCount", "()I", canvas_save_api),
  M("restore", "()V", canvas_save_api),
  M("restoreToCount", "(I)V", canvas_save_api),
  M("translate", "(FF)V", canvas_transform),
  M("scale", "(FF)V", canvas_transform),
  M("scale", "(FFFF)V", canvas_transform),
  M("rotate", "(F)V", canvas_transform),
  M("rotate", "(FFF)V", canvas_transform),
  M("skew", "(FF)V", canvas_transform),
  M("concat", "(Landroid/graphics/Matrix;)V", canvas_transform),
  M("clipRect", "(FFFF)Z", canvas_clip_rect),
  M("clipRect", "(IIII)Z", canvas_clip_rect),
  M("clipRect", "(Landroid/graphics/Rect;)Z", canvas_clip_rect),
  M("clipRect", "(Landroid/graphics/RectF;)Z", canvas_clip_rect),
  M("clipOutRect", "(FFFF)Z", canvas_clip_rect),
  M("clipOutRect", "(IIII)Z", canvas_clip_rect),
  M("clipOutRect", "(Landroid/graphics/Rect;)Z", canvas_clip_rect),
  M("clipOutRect", "(Landroid/graphics/RectF;)Z", canvas_clip_rect),
  M("drawColor", "(I)V", canvas_fill),
  M("drawColor", "(ILandroid/graphics/PorterDuff$Mode;)V", canvas_fill),
  M("drawRGB", "(III)V", canvas_fill),
  M("drawARGB", "(IIII)V", canvas_fill),
  M("drawRect", "(FFFFLandroid/graphics/Paint;)V", canvas_fill),
  M("drawRect", "(Landroid/graphics/Rect;Landroid/graphics/Paint;)V", canvas_fill),
  M("drawRect", "(Landroid/graphics/RectF;Landroid/graphics/Paint;)V", canvas_fill),
  M("<init>", "()V", canvas_set_bitmap),
  M("<init>", "(Landroid/graphics/Bitmap;)V", canvas_set_bitmap),
  M("setBitmap", "(Landroid/graphics/Bitmap;)V", canvas_set_bitmap),
  M("getWidth", "()I", canvas_size), M("getHeight", "()I", canvas_size),
  M("getDensity", "()I", canvas_size),
  M("isHardwareAccelerated", "()Z", canvas_is_accelerated),
  M("enableZ", "()V", empty_void), M("disableZ", "()V", empty_void),
  M("getMatrix", "()Landroid/graphics/Matrix;", canvas_matrix),
  M("getMatrix", "(Landroid/graphics/Matrix;)V", canvas_matrix),
  M("setMatrix", "(Landroid/graphics/Matrix;)V", canvas_matrix),
  M("drawBitmap", "(Landroid/graphics/Bitmap;Landroid/graphics/Matrix;Landroid/graphics/Paint;)V", canvas_draw_bitmap),
  M("drawBitmap", "(Landroid/graphics/Bitmap;Landroid/graphics/Rect;Landroid/graphics/Rect;Landroid/graphics/Paint;)V", canvas_draw_bitmap),
  M("drawBitmap", "(Landroid/graphics/Bitmap;Landroid/graphics/Rect;Landroid/graphics/RectF;Landroid/graphics/Paint;)V", canvas_draw_bitmap),
  M_END
};
/* The display list owns a reference to the pixels independently of Bitmap.recycle.
 * Surface frames already have their own lifetime and follow the producer. */
static dvm_ref recording_bitmap(struct dvm *vm,dvm_ref ref)
{
  struct rt_bitmap *src=bitmap_of(vm,ref);
  if (!bitmap_live(vm,src)) return 0;
  if (src->native_sink || src->surface_frame) return ref;
  if (!src->pixel_refs) {
    src->pixel_refs=malloc(sizeof *src->pixel_refs);
    if (!src->pixel_refs) goto exhausted;
    *src->pixel_refs=1;
  }
  dvm_ref result=dvm_new_object(vm,dvm_object_class(vm,ref));
  struct dvm_object *obj=dvm__obj(vm,result);
  if (!obj) return 0;
  struct rt_bitmap *image=calloc(1,sizeof *image);
  if (!image) {
    dvm__discard_temporary(vm,result);
    goto exhausted;
  }
  *image=(struct rt_bitmap){
    .w=src->w,.h=src->h,.px=src->px,.pixel_refs=src->pixel_refs,
    .density=src->density,.config_index=src->config_index,.color_space=src->color_space,
    .has_alpha=src->has_alpha,.unpremultiplied=src->unpremultiplied,.gen=src->gen
  };
  ++*image->pixel_refs;
  obj->data=image;
  obj->data_destroy=bitmap_destroy;
  if (src->is_mutable)
    (dvm_set_field)(vm,result,"recordedSource","Landroid/graphics/Bitmap;",(union dvm_value){.l=ref});
  return result;
exhausted:
  dvm__throw(vm,"java/lang/OutOfMemoryError","Recorded bitmap");
  return 0;
}

/* Command parameters are snapshotted and RenderNode children remain live. */
static dvm_ref recording_snapshot(struct dvm *vm,dvm_ref ref)
{
  struct dvm_object *src=dvm__obj(vm,ref);
  if(!src) return 0;
  const char *name=src->cls->name;
  if (!strcmp(name,"android/graphics/Bitmap")) return recording_bitmap(vm,ref);
  bool paint=false;
  for(struct dvm_class *c=src->cls; c; c=c->super)
    if(!strcmp(c->name,"android/graphics/Paint")) {
      paint=true;
      break;
    }
  bool copy=src->kind==DVM_OBJ_ARRAY || paint ||
            !strcmp(name,"android/graphics/Matrix") || !strcmp(name,"android/graphics/Path") ||
            !strcmp(name,"android/graphics/Rect") || !strcmp(name,"android/graphics/RectF");
  if(!copy) return ref;
  dvm_ref result;
  if(src->kind==DVM_OBJ_ARRAY) {
    result=dvm_new_array(vm,src->elem_kind,src->cls->desc+1,src->length);
    if(result) memcpy(dvm_array_data(vm,result),src->data,
                        (size_t)src->length*(src->elem_kind=='J' || src->elem_kind=='D' ? 8 :
                                             src->elem_kind=='B' || src->elem_kind=='Z' ? 1 : src->elem_kind=='C' || src->elem_kind=='S' ? 2 : 4));
    return result;
  }
  result=dvm_new_object(vm,src->cls);
  if(!result) return 0;
  struct dvm_object *dst=dvm__obj(vm,result);
  if(src->slots) memcpy(dst->slots,src->slots,src->cls->islots*sizeof(*src->slots));
  if(!strcmp(name,"android/graphics/Matrix")) {
    (dvm_set_field)(vm,result,"values","[F",(union dvm_value) {
      0
    });
    float *from=matrix_values(vm,ref),*to=matrix_values(vm,result);
    if(!from || !to) return 0;
    memcpy(to,from,9*sizeof(float));
  } else if(!strcmp(name,"android/graphics/Path")) {
    luna_path *from=path_of(vm,ref),*to=path_of(vm,result);
    if(!from || !to || !luna_path_append(to,from,NULL)) return 0;
    to->fill=from->fill;
  }
  return result;
}
static bool recording_reserve(struct dvm *vm,struct canvas_state *state)
{
  if(!state || !state->recording_active) {
    dvm__throw(vm,"java/lang/IllegalStateException","RecordingCanvas is not recording");
    return false;
  }
  if(state->command_count==state->command_capacity) {
    size_t cap=state->command_capacity ? state->command_capacity*2 : 32;
    if(cap<state->command_capacity || cap>SIZE_MAX/sizeof(struct render_command)) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","Display list");
      return false;
    }
    struct render_command *grown=realloc(state->commands,cap*sizeof(*grown));
    if(!grown) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","Display list");
      return false;
    }
    state->commands=grown;
    state->command_capacity=cap;
  }
  return true;
}
static void recording_release_args(struct dvm *vm,const struct render_command *command)
{
  for (size_t i=0; i<sizeof command->args/sizeof command->args[0]; ++i)
    if (command->owned_args&(1u<<i)) dvm__discard_temporary(vm,command->args[i].l);
}

static void recording_discard(struct dvm *vm,dvm_ref canvas)
{
  if (!canvas) return;
  struct canvas_state *state=canvas_state(vm,canvas);
  if (!state) return;
  for (size_t i=0; i<state->command_count; ++i) {
    recording_release_args(vm,&state->commands[i]);
    if(state->commands[i].kind==RENDER_TEXT) free(state->commands[i].text.glyphs);
  }
  free(state->commands);
  state->commands=NULL;
  state->command_count=state->command_capacity=0;
  free(state->deps);
  state->deps=NULL;
  state->ndeps=0;
}

static bool recording_text_run(struct dvm *vm,dvm_ref canvas,dvm_ref paint,
                               const struct luna_text_run *run,float x,float baseline,bool apply_align,union dvm_value *out)
{
  struct canvas_state *state=canvas_state(vm,canvas);
  if(!recording_reserve(vm,state)) return false;
  struct render_command command= {.kind=RENDER_TEXT,.text=*run};
  command.text.glyphs=NULL;
  if(run->count) {
    if(run->count>SIZE_MAX/sizeof(*run->glyphs) ||
        !(command.text.glyphs=malloc(run->count*sizeof(*run->glyphs)))) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","Recorded glyphs");
      return false;
    }
    memcpy(command.text.glyphs,run->glyphs,run->count*sizeof(*run->glyphs));
  }
  dvm_ref snapshot=recording_snapshot(vm,paint);
  if(!snapshot) {
    free(command.text.glyphs);
    return false;
  }
  command.args[0].l=snapshot;
  if (snapshot!=paint) command.owned_args=1;
  command.args[1].f=x;
  command.args[2].f=baseline;
  command.args[3].i=apply_align;
  state->commands[state->command_count++]=command;
  RETV();
}
static bool recording_canvas_call(struct dvm *vm,dvm_ref self,
                                  const union dvm_value *args,int nargs,union dvm_value *out)
{
  struct canvas_state *state=canvas_state(vm,self);
  if(!state || !state->recording_active) {
    dvm__throw(vm,"java/lang/IllegalStateException","RecordingCanvas is not recording");
    return false;
  }
  const char *name=builtin_name(vm),*sig=builtin_sig(vm);
  if(dvm_streq(name,"isHardwareAccelerated")) RETI(1);
  struct dvm_method *method=dvm_find_method(vm,dvm_find_class(vm,"android/graphics/Canvas"),name,sig);
  if(!method) return false;
  bool query=!strncmp(name,"get",3);
  if(query) return dvm_call(vm,method,self,args,nargs,out);
  if(dvm_streq(name,"setBitmap") || dvm_streq(name,"<init>")) {
    dvm__throw(vm,"java/lang/RuntimeException","Cannot set a bitmap on a RecordingCanvas");
    return false;
  }
  if(nargs>8) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Canvas argument count");
    return false;
  }
  if(!recording_reserve(vm,state)) return false;
  struct render_command command= {.method=method,.nargs=nargs};
  if (dvm_streq(name,"enableZ")) command.kind=RENDER_Z_ON;
  if (dvm_streq(name,"disableZ")) command.kind=RENDER_Z_OFF;
  if (dvm_streq(name,"drawRenderNode")) {
    command.kind=RENDER_NODE;
    canvas_read_matrix(vm,self,command.node_matrix);
  }
  memcpy(command.args,args,(size_t)nargs*sizeof(*args));
  const char *type=sig+1;
  for(int i=0; i<nargs; ++i) {
    if(*type=='L' || *type=='[') {
      if(args[i].l) {
        command.args[i].l=recording_snapshot(vm,args[i].l);
        if(!command.args[i].l) {
          recording_release_args(vm,&command);
          if(!dvm_exception(vm)) dvm__throw(vm,"java/lang/OutOfMemoryError","Display list snapshot");
          return false;
        }
        if (command.args[i].l!=args[i].l) command.owned_args|=1u<<i;
      }
      while(*type=='[') ++type;
      if(*type=='L') {
        while(*type && *type!=';') ++type;
      }
    }
    ++type;
  }
  /* Save counts and matrices are observable during recording. Raster drawing
   * waits until replay, and cannot modify a target bitmap during recording. */
  bool drawing=!strncmp(name,"draw",4);
  if(!drawing && !dvm_call(vm,method,self,args,nargs,out)) {
    recording_release_args(vm,&command);
    return false;
  }
  state->commands[state->command_count++]=command;
  if(drawing) RETV();
  return true;
}
static const struct rt_method rt_recording_canvas[] = {
  M("drawCircle", "(FFFLandroid/graphics/Paint;)V", recording_canvas_call),
  M("drawOval", "(Landroid/graphics/RectF;Landroid/graphics/Paint;)V", recording_canvas_call),
  M("drawOval", "(FFFFLandroid/graphics/Paint;)V", recording_canvas_call),
  M("drawArc", "(Landroid/graphics/RectF;FFZLandroid/graphics/Paint;)V", recording_canvas_call),
  M("drawArc", "(FFFFFFZLandroid/graphics/Paint;)V", recording_canvas_call),
  M("drawLine", "(FFFFLandroid/graphics/Paint;)V", recording_canvas_call),
  M("drawPoint", "(FFLandroid/graphics/Paint;)V", recording_canvas_call),
  M("drawPaint", "(Landroid/graphics/Paint;)V", recording_canvas_call),

  M("saveLayer", "(Landroid/graphics/RectF;Landroid/graphics/Paint;)I", recording_canvas_call),
  M("saveLayer", "(Landroid/graphics/RectF;Landroid/graphics/Paint;I)I", recording_canvas_call),
  M("saveLayer", "(FFFFLandroid/graphics/Paint;)I", recording_canvas_call),
  M("saveLayer", "(FFFFLandroid/graphics/Paint;I)I", recording_canvas_call),
  M("saveLayerAlpha", "(Landroid/graphics/RectF;I)I", recording_canvas_call),
  M("saveLayerAlpha", "(Landroid/graphics/RectF;II)I", recording_canvas_call),
  M("saveLayerAlpha", "(FFFFI)I", recording_canvas_call),
  M("saveLayerAlpha", "(FFFFII)I", recording_canvas_call),
  M("drawTextRun","([CIIIIFFZLandroid/graphics/Paint;)V",canvas_draw_text_run),
  M("drawTextRun","(Ljava/lang/CharSequence;IIIIFFZLandroid/graphics/Paint;)V",canvas_draw_text_run),
  M("getClipBounds","(Landroid/graphics/Rect;)Z",recording_canvas_call),
  M("getClipBounds","()Landroid/graphics/Rect;",recording_canvas_call),
  M("clipRect","(FFFFLandroid/graphics/Region$Op;)Z",recording_canvas_call),
  M("clipRect","(IIIILandroid/graphics/Region$Op;)Z",recording_canvas_call),
  M("clipRect","(Landroid/graphics/Rect;Landroid/graphics/Region$Op;)Z",recording_canvas_call),
  M("clipRect","(Landroid/graphics/RectF;Landroid/graphics/Region$Op;)Z",recording_canvas_call),
  M("clipPath","(Landroid/graphics/Path;Landroid/graphics/Region$Op;)Z",recording_canvas_call),
  M("drawRoundRect", "(Landroid/graphics/RectF;FFLandroid/graphics/Paint;)V", recording_canvas_call),
  M("drawRoundRect", "(FFFFFFLandroid/graphics/Paint;)V", recording_canvas_call),
  M("drawRenderNode", "(Landroid/graphics/RenderNode;)V", recording_canvas_call),
  M("enableZ", "()V", recording_canvas_call), M("disableZ", "()V", recording_canvas_call),
  M("drawText","(Ljava/lang/String;FFLandroid/graphics/Paint;)V",recording_canvas_call),
  M("drawText","(Ljava/lang/String;IIFFLandroid/graphics/Paint;)V",recording_canvas_call),
  M("drawText","(Ljava/lang/CharSequence;IIFFLandroid/graphics/Paint;)V",recording_canvas_call),
  M("drawText","([CIIFFLandroid/graphics/Paint;)V",recording_canvas_call),
  M("drawPath","(Landroid/graphics/Path;Landroid/graphics/Paint;)V",recording_canvas_call),
  M("clipPath","(Landroid/graphics/Path;)Z",recording_canvas_call),
  M("clipOutPath","(Landroid/graphics/Path;)Z",recording_canvas_call),
  M("save", "()I", recording_canvas_call),
  M("save", "(I)I", recording_canvas_call),
  M("getSaveCount", "()I", recording_canvas_call),
  M("restore", "()V", recording_canvas_call),
  M("restoreToCount", "(I)V", recording_canvas_call),
  M("translate", "(FF)V", recording_canvas_call),
  M("scale", "(FF)V", recording_canvas_call),
  M("scale", "(FFFF)V", recording_canvas_call),
  M("rotate", "(F)V", recording_canvas_call),
  M("rotate", "(FFF)V", recording_canvas_call),
  M("skew", "(FF)V", recording_canvas_call),
  M("concat", "(Landroid/graphics/Matrix;)V", recording_canvas_call),
  M("clipRect", "(FFFF)Z", recording_canvas_call),
  M("clipRect", "(IIII)Z", recording_canvas_call),
  M("clipRect", "(Landroid/graphics/Rect;)Z", recording_canvas_call),
  M("clipRect", "(Landroid/graphics/RectF;)Z", recording_canvas_call),
  M("clipOutRect", "(FFFF)Z", recording_canvas_call),
  M("clipOutRect", "(IIII)Z", recording_canvas_call),
  M("clipOutRect", "(Landroid/graphics/Rect;)Z", recording_canvas_call),
  M("clipOutRect", "(Landroid/graphics/RectF;)Z", recording_canvas_call),
  M("drawColor", "(I)V", recording_canvas_call),
  M("drawColor", "(ILandroid/graphics/PorterDuff$Mode;)V", recording_canvas_call),
  M("drawRGB", "(III)V", recording_canvas_call),
  M("drawARGB", "(IIII)V", recording_canvas_call),
  M("drawRect", "(FFFFLandroid/graphics/Paint;)V", recording_canvas_call),
  M("drawRect", "(Landroid/graphics/Rect;Landroid/graphics/Paint;)V", recording_canvas_call),
  M("drawRect", "(Landroid/graphics/RectF;Landroid/graphics/Paint;)V", recording_canvas_call),
  M("<init>", "()V", recording_canvas_call),
  M("<init>", "(Landroid/graphics/Bitmap;)V", recording_canvas_call),
  M("setBitmap", "(Landroid/graphics/Bitmap;)V", recording_canvas_call),
  M("getWidth", "()I", recording_canvas_call), M("getHeight", "()I", recording_canvas_call),
  M("getDensity", "()I", recording_canvas_call),
  M("isHardwareAccelerated", "()Z", recording_canvas_call),
  M("getMatrix", "()Landroid/graphics/Matrix;", recording_canvas_call),
  M("getMatrix", "(Landroid/graphics/Matrix;)V", recording_canvas_call),
  M("setMatrix", "(Landroid/graphics/Matrix;)V", recording_canvas_call),
  M("drawBitmap", "(Landroid/graphics/Bitmap;Landroid/graphics/Matrix;Landroid/graphics/Paint;)V", recording_canvas_call),
  M("drawBitmap", "(Landroid/graphics/Bitmap;Landroid/graphics/Rect;Landroid/graphics/Rect;Landroid/graphics/Paint;)V", recording_canvas_call),
  M("drawBitmap", "(Landroid/graphics/Bitmap;Landroid/graphics/Rect;Landroid/graphics/RectF;Landroid/graphics/Paint;)V", recording_canvas_call),
  M_END
};
static bool x_clip_to_outline(struct dvm *vm,dvm_ref canvas,dvm_ref outline);
static bool x_view_clip_to_outline(struct dvm *vm,dvm_ref view,dvm_ref canvas);
static const struct rt_field rt_render_node_fields[]= {
  {"outline","Landroid/graphics/Outline;"},{"clipToOutline","Z"},
  {"hasOverlappingRendering","Z"},{"usesCompositingLayer","Z"},
  {"recording","Landroid/graphics/RecordingCanvas;"},
  {"displayList","Landroid/graphics/RecordingCanvas;"},
  {"left","I"},{"top","I"},{"right","I"},{"bottom","I"},
  {"translationX","F"},{"translationY","F"},{"translationZ","F"},{"elevation","F"},
  {"scaleX","F"},{"scaleY","F"},
  {"rotationZ","F"},{"pivotX","F"},{"pivotY","F"},{"pivotExplicit","Z"},
  {"clipToBounds","Z"},{"alpha","F"},
  {"outline","Landroid/graphics/Outline;"},{"clipToOutline","Z"},
  {"hasOverlappingRendering","Z"},{"usesCompositingLayer","Z"},F_END
};
static float render_node_float(struct dvm *vm,dvm_ref self,const char *field)
{
  union dvm_value value= {0};
  (dvm_get_field)(vm,self,field,"F",&value);
  return value.f;
}
/* RenderNode.setAlpha / getAlpha: how opaque the node and everything it draws
 * is.  Compose fades a layer in and out with it, and keeps the layer it is
 * fading away at zero until it is dropped. */
static bool render_node_alpha(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  const float old=render_node_float(vm,self,"alpha");
  if(builtin_is("getAlpha")) RETF(old);
  const float value=fminf(fmaxf(args[0].f,0.f),1.f);
  (dvm_set_field)(vm,self,"alpha","F",(union dvm_value) {
    .f=value
  });
  RETI(old!=value);
}
static void render_node_pivot(struct dvm *vm,dvm_ref self,float *x,float *y)
{
  union dvm_value explicit= {0};
  (dvm_get_field)(vm,self,"pivotExplicit","Z",&explicit);
  if(!explicit.i) {
    float px=(float)((int32_t)((uint32_t)rt_get_int(vm,self,"right")-(uint32_t)rt_get_int(vm,self,"left")))*.5f;
    float py=(float)((int32_t)((uint32_t)rt_get_int(vm,self,"bottom")-(uint32_t)rt_get_int(vm,self,"top")))*.5f;
    (dvm_set_field)(vm,self,"pivotX","F",(union dvm_value) {
      .f=px
    });
    (dvm_set_field)(vm,self,"pivotY","F",(union dvm_value) {
      .f=py
    });
  }
  *x=render_node_float(vm,self,"pivotX");
  *y=render_node_float(vm,self,"pivotY");
}
static void render_node_matrix(struct dvm *vm,dvm_ref self,float matrix[9])
{
  float px,py;
  render_node_pivot(vm,self,&px,&py);
  float sx=render_node_float(vm,self,"scaleX"),sy=render_node_float(vm,self,"scaleY");
  float radians=render_node_float(vm,self,"rotationZ")*(float)(M_PI/180.0),c=cosf(radians),sin=sinf(radians);
  float local[]= {c*sx,-sin*sy,render_node_float(vm,self,"translationX")+px-c*sx*px+sin*sy*py,
                  sin*sx,c*sy,render_node_float(vm,self,"translationY")+py-sin*sx*px-c*sy*py,0,0,1
                 };
  memcpy(matrix,local,sizeof local);
}
static bool render_node_transform(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  const char *name=builtin_name(vm);
  if(dvm_streq(name,"getMatrix") || dvm_streq(name,"hasIdentityMatrix")) {
    float matrix[9];
    render_node_matrix(vm,self,matrix);
    if(dvm_streq(name,"hasIdentityMatrix")) {
      const float identity[]= {1,0,0,0,1,0,0,0,1};
      bool same=true;
      for(int i=0; i<9; ++i) same=same && matrix[i]==identity[i];
      RETI(same);
    }
    if(!args[0].l) {
      dvm__throw(vm,"java/lang/NullPointerException","outMatrix");
      return false;
    }
    float *dst=matrix_values(vm,args[0].l);
    if(!dst) return false;
    memcpy(dst,matrix,sizeof matrix);
    RETV();
  }
  if(dvm_streq(name,"resetPivot") || dvm_streq(name,"isPivotExplicitlySet")) {
    union dvm_value value= {0};
    (dvm_get_field)(vm,self,"pivotExplicit","Z",&value);
    if(name[0]=='r') (dvm_set_field)(vm,self,"pivotExplicit","Z",(union dvm_value) {
      0
    });
    RETI(value.i);
  }
  const char *properties[]= {"translationX","translationY","scaleX","scaleY","rotationZ","pivotX","pivotY","translationZ","elevation"};
  const char *suffixes[]= {"TranslationX","TranslationY","ScaleX","ScaleY","RotationZ","PivotX","PivotY","TranslationZ","Elevation"};
  for(size_t i=0; i<sizeof properties/sizeof *properties; ++i) if(!strcmp(name+3,suffixes[i])) {
      bool pivot=i==5 || i==6;
      if(pivot) {
        float px,py;
        render_node_pivot(vm,self,&px,&py);
      }
      float old=render_node_float(vm,self,properties[i]);
      if(name[0]=='g') RETF(old);
      bool changed=old!=args[0].f;
      if(pivot) {
        union dvm_value explicit= {0};
        (dvm_get_field)(vm,self,"pivotExplicit","Z",&explicit);
        changed=changed || !explicit.i;
        (dvm_set_field)(vm,self,"pivotExplicit","Z",(union dvm_value) {
          .i=1
        });
      }
      (dvm_set_field)(vm,self,properties[i],"F",args[0]);
      RETI(changed);
    }
  return false;
}
static bool render_node_position(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  bool changed=false;
  const char *fields[]= {"left","top","right","bottom"};
  for(int i=0; i<4; ++i) {
    changed|=rt_get_int(vm,self,fields[i])!=args[i].i;
    rt_set_int(vm,self,fields[i],args[i].i);
  }
  RETI(changed);
}
static uint64_t g_recording_serial;
static bool render_node_record(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value current= {0},list= {0};
  (dvm_get_field)(vm,self,"recording","Landroid/graphics/RecordingCanvas;",&current);
  (dvm_get_field)(vm,self,"displayList","Landroid/graphics/RecordingCanvas;",&list);
  const char *name=builtin_name(vm);
  if(dvm_streq(name,"hasDisplayList")) RETI(list.l!=0);
  if(dvm_streq(name,"discardDisplayList")) {
    (dvm_set_field)(vm,self,"displayList","Landroid/graphics/RecordingCanvas;",(union dvm_value) {
      0
    });
    recording_discard(vm,list.l);
    RETV();
  }
  if(dvm_streq(name,"beginRecording")) {
    if(current.l) {
      dvm__throw(vm,"java/lang/IllegalStateException","Recording already in progress");
      return false;
    }
    dvm_ref canvas=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/RecordingCanvas"));
    struct canvas_state *state=canvas_state(vm,canvas);
    if(!state) return false;
    state->recording=state->recording_active=true;
    state->serial=++g_recording_serial;
    state->viewport_width=nargs ? args[0].i : (int32_t)((uint32_t)rt_get_int(vm,self,"right")-(uint32_t)rt_get_int(vm,self,"left"));
    state->viewport_height=nargs ? args[1].i : (int32_t)((uint32_t)rt_get_int(vm,self,"bottom")-(uint32_t)rt_get_int(vm,self,"top"));
    (dvm_set_field)(vm,self,"recording","Landroid/graphics/RecordingCanvas;",(union dvm_value) {
      .l=canvas
    });
    RETL(canvas);
  }
  if(!current.l) {
    dvm__throw(vm,"java/lang/IllegalStateException","No recording in progress");
    return false;
  }
  struct canvas_state *state=canvas_state(vm,current.l);
  if(!state) return false;
  state->recording_active=false;
  (dvm_set_field)(vm,self,"displayList","Landroid/graphics/RecordingCanvas;",current);
  (dvm_set_field)(vm,self,"recording","Landroid/graphics/RecordingCanvas;",(union dvm_value) {
    0
  });
  recording_discard(vm,list.l);
  RETV();
}
static bool render_node_clip(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  union dvm_value old= {0};
  (dvm_get_field)(vm,self,"clipToBounds","Z",&old);
  (dvm_set_field)(vm,self,"clipToBounds","Z",args[0]);
  RETI((old.i!=0)!=(args[0].i!=0));
}
static bool canvas_replay_command(struct dvm *vm,dvm_ref canvas,
                                  const struct render_command *command,
                                  const float base[9],int save_offset)
{
  union dvm_value ignored={0};
  if (command->kind==RENDER_TEXT)
    return canvas_text_run(vm,canvas,command->args[0].l,&command->text,
                           command->args[1].f,command->args[2].f,command->args[3].i!=0,&ignored);
  if (command->kind==RENDER_CHILD) {
    union dvm_value draw[]={{.l=canvas},command->args[0],command->args[2]};
    return vg_draw_child(vm,command->args[1].l,draw,3,&ignored);
  }
  if (command->kind==RENDER_Z_ON || command->kind==RENDER_Z_OFF) return true;
  union dvm_value values[8];
  memcpy(values,command->args,sizeof values);
  if (dvm_streq(command->method->name,"restoreToCount")) values[0].i+=save_offset;
  if (dvm_streq(command->method->name,"setMatrix")) {
    const float identity[9]={1,0,0,0,1,0,0,0,1};
    float composed[9];
    const float *local=values[0].l ? matrix_values(vm,values[0].l) : identity;
    if (!local) return false;
    mat_mul(composed,base,local);
    return canvas_write_matrix(vm,canvas,composed);
  }
  return dvm_call(vm,command->method,canvas,values,command->nargs,&ignored);
}

static float canvas_command_z(struct dvm *vm,const struct render_command *command)
{
  if (command->kind==RENDER_CHILD) return ui_view_z(vm,command->args[0].l);
  if (command->kind==RENDER_NODE)
    return render_node_float(vm,command->args[0].l,"elevation") +
           render_node_float(vm,command->args[0].l,"translationZ");
  return 0;
}

struct canvas_z_entry {
  const struct render_command *command;
  float z;
};

static bool canvas_replay_z_node(struct dvm *vm,dvm_ref canvas,
                                 const struct render_command *command,const float base[9])
{
  float original[9],matrix[9];
  canvas_read_matrix(vm,canvas,original);
  mat_mul(matrix,base,command->node_matrix);
  bool ok=canvas_write_matrix(vm,canvas,matrix) &&
          canvas_replay_command(vm,canvas,command,base,0);
  return canvas_write_matrix(vm,canvas,original) && ok;
}

/* A recording's Z barriers delimit the RenderNodes reordered together.
 * Negative nodes draw at the start, positive nodes at the end. Other
 * operations execute in place, including zero-Z child draws. */
static bool canvas_replay_z_section(struct dvm *vm,dvm_ref canvas,
                                    const struct render_command *begin,
                                    const struct render_command *end,
                                    const float base[9],int save_offset)
{
  struct canvas_z_entry local[16],*nodes=local;
  size_t count=0,capacity=sizeof local/sizeof *local;
  bool good=true;
  for (const struct render_command *command=begin; command<end; ++command) {
    float z=canvas_command_z(vm,command);
    if (!(z<0.f || z>0.f)) continue;
    if (count==capacity) {
      size_t next=capacity*2;
      struct canvas_z_entry *grown=next>capacity && next<=SIZE_MAX/sizeof *nodes
                                     ? malloc(next*sizeof *nodes) : NULL;
      if (!grown) {
        dvm__throw(vm,"java/lang/OutOfMemoryError","Canvas Z order");
        good=false;
        break;
      }
      memcpy(grown,nodes,count*sizeof *nodes);
      if (nodes!=local) free(nodes);
      nodes=grown;
      capacity=next;
    }
    size_t position=count++;
    while (position>0 && nodes[position-1].z>z) {
      nodes[position]=nodes[position-1];
      --position;
    }
    nodes[position]=(struct canvas_z_entry){command,z};
  }
  size_t positive=0;
  for (; good && positive<count && nodes[positive].z<0.f; ++positive)
    good=canvas_replay_z_node(vm,canvas,nodes[positive].command,base);
  for (const struct render_command *command=begin; good && command<end; ++command) {
    float z=canvas_command_z(vm,command);
    if (!(z<0.f || z>0.f)) good=canvas_replay_command(vm,canvas,command,base,save_offset);
  }
  for (; good && positive<count; ++positive)
    good=canvas_replay_z_node(vm,canvas,nodes[positive].command,base);
  if (nodes!=local) free(nodes);
  return good;
}

static bool canvas_replay_commands(struct dvm *vm,dvm_ref canvas,const struct canvas_state *recording,
                                   const float base[9],int save_offset)
{
  for (size_t i=0; i<recording->command_count; ++i) {
    const struct render_command *command=&recording->commands[i];
    if (command->kind!=RENDER_Z_ON) {
      if (!canvas_replay_command(vm,canvas,command,base,save_offset)) return false;
      continue;
    }
    size_t end=i+1;
    while (end<recording->command_count && recording->commands[end].kind!=RENDER_Z_OFF) ++end;
    if (!canvas_replay_z_section(vm,canvas,command+1,recording->commands+end,base,save_offset)) return false;
    i=end;
  }
  return true;
}

static bool canvas_replay_render_node(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  dvm_ref node=args[0].l;
  if(!node) {
    dvm__throw(vm,"java/lang/NullPointerException","renderNode");
    return false;
  }
  union dvm_value list= {0};
  (dvm_get_field)(vm,node,"displayList","Landroid/graphics/RecordingCanvas;",&list);
  if(!list.l) RETV();
  struct canvas_state *recording=canvas_state(vm,list.l);
  if(!recording) return false;
  union dvm_value saved= {0},ignored= {0};
  if(!am_vcall(vm,self,"save","()I",NULL,0,&saved)) return false;
  union dvm_value shift[]= {{.f=(float)rt_get_int(vm,node,"left")},{.f=(float)rt_get_int(vm,node,"top")}};
  bool good=am_vcall(vm,self,"translate","(FF)V",shift,2,&ignored);
  float base[9],local[9];
  canvas_read_matrix(vm,self,base);
  render_node_matrix(vm,node,local);
  mat_mul(base,base,local);
  if(good) good=canvas_write_matrix(vm,self,base);
  union dvm_value clip= {0};
  (dvm_get_field)(vm,node,"clipToBounds","Z",&clip);
  if(good && clip.i) {
    union dvm_value rect[]= {{.i=0},{.i=0},{.i=(int32_t)((uint32_t)rt_get_int(vm,node,"right")-(uint32_t)rt_get_int(vm,node,"left"))},
      {.i=(int32_t)((uint32_t)rt_get_int(vm,node,"bottom")-(uint32_t)rt_get_int(vm,node,"top"))}
    };
    good=am_vcall(vm,self,"clipRect","(IIII)Z",rect,4,&ignored);
  }
  bool clipped_away=false;
  if(good && rt_get_int(vm,node,"clipToOutline")) {
    union dvm_value outline= {0},empty= {0};
    (dvm_get_field)(vm,node,"outline","Landroid/graphics/Outline;",&outline);
    /* An outline that was set and is empty clips everything (a node with no
     * outline at all does not clip).  Compose parks an item it does not want
     * drawn, such as the copy of a sticky header that is not stuck, in a node
     * of no size with exactly this. */
    if(outline.l && am_vcall(vm,outline.l,"isEmpty","()Z",NULL,0,&empty) && empty.i) clipped_away=true;
    else if(outline.l) good=x_clip_to_outline(vm,self,outline.l);
  }
  float replay_base[9];
  canvas_read_matrix(vm,self,replay_base);
  const float alpha=render_node_float(vm,node,"alpha");
  const bool invisible=alpha<=0.f || clipped_away;
  if(good && !invisible && alpha<1.f) {
    /* Everything the node draws is faded together, so it goes through a layer. */
    union dvm_value layer[]= {{.f=0},{.f=0},
      {.f=(float)((uint32_t)rt_get_int(vm,node,"right")-(uint32_t)rt_get_int(vm,node,"left"))},
      {.f=(float)((uint32_t)rt_get_int(vm,node,"bottom")-(uint32_t)rt_get_int(vm,node,"top"))},
      {.i=(int32_t)lroundf(alpha*255.f)}
    };
    good=am_vcall(vm,self,"saveLayerAlpha","(FFFFI)I",layer,5,&ignored);
  }
  if(good && !invisible)
    good=canvas_replay_commands(vm,self,recording,replay_base,saved.i);
  dvm_ref raised=vm->exception;
  if(raised) dvm_clear_exception(vm);
  bool restored=am_vcall(vm,self,"restoreToCount","(I)V",&saved,1,&ignored);
  if(raised) vm->exception=raised;
  if(!good || !restored) return false;
  RETV();
}


/* ---- Skipping a redraw that would repeat the last one -------------------
 *
 * A view redraws whenever anything in it invalidates -- a video playing in an
 * AndroidView does so every frame -- and a redraw replays every layer's display
 * list into the view's bitmap, which is most of a frame's cost.  Measured on a
 * playing video, nine in ten of those redraws produced exactly the pixels
 * already there.
 *
 * What a replay draws is fixed by: the display lists of the node and of every
 * node it draws, those nodes' own properties, the Bitmaps (and shaders) they
 * draw with, and the canvas's matrix and clip.  render_replay_sig() folds all
 * of that into one number *before* anything is drawn; when it equals the number
 * the last capture of this view ended on, and the bitmap has not been touched
 * since, the replay (and the clear before it) is skipped.  Anything the
 * signature cannot cover -- a mutable CharSequence, an object of a kind not
 * listed -- makes the list "unsafe", and it is drawn as before. */
static void sig_mix(uint64_t *h,uint64_t v)
{
  *h=(*h^v)*UINT64_C(1099511628211);
  *h^=*h>>32;
}
static void sig_mix_float(uint64_t *h,float f)
{
  uint32_t bits;
  memcpy(&bits,&f,sizeof bits);
  sig_mix(h,bits);
}
/* Reads one parameter descriptor starting at *p, leaving *p after it. */
static bool render_param(const char **p,char *kind,const char **desc,size_t *length)
{
  const char *q=*p;
  if(!*q || *q==')') return false;
  *kind=*q;
  *desc=q;
  while(*q=='[') ++q;
  if(*q=='L') {
    while(*q && *q!=';') ++q;
    if(*q) ++q;
  } else if(*q) ++q;
  *length=(size_t)(q-*desc);
  *p=q;
  return true;
}
static bool render_desc_is(const char *desc,size_t length,const char *want)
{
  return strlen(want)==length && !strncmp(desc,want,length);
}
static bool render_add_dep(struct canvas_state *list,dvm_ref ref,enum render_dep_kind kind)
{
  struct render_dep *grown=realloc(list->deps,(list->ndeps+1)*sizeof *grown);
  if(!grown) return false;
  list->deps=grown;
  list->deps[list->ndeps].ref=ref;
  list->deps[list->ndeps].kind=kind;
  ++list->ndeps;
  return true;
}
/* A paint's live parts.  Gradients, filters and effects are immutable objects,
 * so their identity says what they are; a shader that reads a Bitmap or other
 * shaders is not simple enough to vouch for. */
static bool render_paint_deps(struct dvm *vm,struct canvas_state *list,dvm_ref paint)
{
  static const struct { const char *name,*type; } live[]= {
    {"shader","Landroid/graphics/Shader;"},{"colorFilter","Landroid/graphics/ColorFilter;"},
    {"maskFilter","Landroid/graphics/MaskFilter;"},{"pathEffect","Landroid/graphics/PathEffect;"},
  };
  for(size_t i=0; i<sizeof live/sizeof *live; ++i) {
    union dvm_value v= {0};
    if(!(dvm_get_field)(vm,paint,live[i].name,live[i].type,&v) || !v.l) continue;
    if(i==0) {
      const char *name=dvm_object_class(vm,v.l)->name;
      if(strcmp(name,"android/graphics/LinearGradient") && strcmp(name,"android/graphics/RadialGradient") &&
          strcmp(name,"android/graphics/SweepGradient")) return false;
    }
    if(!render_add_dep(list,v.l,RENDER_DEP_OBJECT)) return false;
  }
  return true;
}
/* Scans a recorded list once: which child nodes, bitmaps and objects it reads
 * from, and whether anything in it is beyond what the signature can vouch for. */
static void render_list_scan(struct dvm *vm,struct canvas_state *list)
{
  list->scanned=true;
  for(size_t i=0; i<list->command_count && !list->unsafe; ++i) {
    const struct render_command *command=&list->commands[i];
    if(command->kind==RENDER_CHILD) {
      list->unsafe=true;
      break;
    }
    if(command->kind==RENDER_TEXT) {
      if(!command->args[0].l || !render_paint_deps(vm,list,command->args[0].l)) list->unsafe=true;
      continue;
    }
    const char *sig=command->method->sig;
    if(!sig || *sig!='(') {
      list->unsafe=true;
      break;
    }
    const char *p=sig+1,*desc;
    char kind;
    size_t length;
    for(int a=0; a<command->nargs && render_param(&p,&kind,&desc,&length); ++a) {
      if(kind!='L' && kind!='[') continue;
      const dvm_ref ref=command->args[a].l;
      if(!ref) continue;
      if(kind=='[' || render_desc_is(desc,length,"Landroid/graphics/Matrix;") ||
          render_desc_is(desc,length,"Landroid/graphics/Path;") ||
          render_desc_is(desc,length,"Landroid/graphics/Rect;") ||
          render_desc_is(desc,length,"Landroid/graphics/RectF;") ||
          render_desc_is(desc,length,"Landroid/graphics/Region$Op;") ||
          render_desc_is(desc,length,"Landroid/graphics/PorterDuff$Mode;") ||
          render_desc_is(desc,length,"Ljava/lang/String;")) continue;   /* copied or immutable */
      if(render_desc_is(desc,length,"Landroid/graphics/Paint;")) {
        if(!render_paint_deps(vm,list,ref)) list->unsafe=true;
        continue;
      }
      const bool node=render_desc_is(desc,length,"Landroid/graphics/RenderNode;");
      if(node || render_desc_is(desc,length,"Landroid/graphics/Bitmap;")) {
        if(!render_add_dep(list,ref,node ? RENDER_DEP_NODE : RENDER_DEP_BITMAP)) list->unsafe=true;
        continue;
      }
      list->unsafe=true;        /* a kind this does not know how to compare */
    }
  }
}
static bool render_node_sig(struct dvm *vm,dvm_ref node,int depth,uint64_t *h)
{
  if(depth>24 || !dvm__obj(vm,node)) return false;
  static const char *const ints[]= {"left","top","right","bottom"};
  static const char *const floats[]= {"translationX","translationY","translationZ","elevation","scaleX","scaleY","rotationZ","pivotX","pivotY","alpha"};
  for(int i=0; i<4; ++i) sig_mix(h,(uint32_t)rt_get_int(vm,node,ints[i]));
  for(size_t i=0; i<sizeof floats/sizeof *floats; ++i) sig_mix_float(h,render_node_float(vm,node,floats[i]));
  static const char *const flags[]= {"pivotExplicit","clipToBounds","clipToOutline"};
  for(int i=0; i<3; ++i) {
    union dvm_value flag= {0};
    (void)(dvm_get_field)(vm,node,flags[i],"Z",&flag);
    sig_mix(h,flag.i!=0);
  }
  union dvm_value outline= {0},list= {0};
  (void)(dvm_get_field)(vm,node,"outline","Landroid/graphics/Outline;",&outline);
  if(outline.l) {
    const struct dvm_object *o=dvm__obj(vm,outline.l);
    if(!o || !o->cls) return false;
    sig_mix(h,1);
    for(int i=0; o->slots && i<o->cls->islots; ++i) sig_mix(h,(uint64_t)o->slots[i].j);
  } else sig_mix(h,0);
  (void)(dvm_get_field)(vm,node,"displayList","Landroid/graphics/RecordingCanvas;",&list);
  if(!list.l) {
    sig_mix(h,0);
    return true;
  }
  struct canvas_state *recording=canvas_state(vm,list.l);
  if(!recording || recording->recording_active) return false;
  if(!recording->scanned) render_list_scan(vm,recording);
  if(recording->unsafe || !recording->serial) return false;
  sig_mix(h,recording->serial);
  for(size_t i=0; i<recording->ndeps; ++i) {
    const dvm_ref ref=recording->deps[i].ref;
    switch(recording->deps[i].kind) {
    case RENDER_DEP_NODE:
      if(!render_node_sig(vm,ref,depth+1,h)) return false;
      break;
    case RENDER_DEP_BITMAP: {
      const struct rt_bitmap *bitmap=bitmap_of(vm,ref);
      if(!bitmap) return false;
      sig_mix(h,ref);
      sig_mix(h,bitmap->gen);
      const struct rt_bitmap *source=bitmap_of(vm,ui_obj(vm,ref,"recordedSource","Landroid/graphics/Bitmap;"));
      if (source && source->px==bitmap->px) sig_mix(h,source->gen);
      sig_mix(h,((uint64_t)(uint32_t)bitmap->w<<32)|(uint32_t)bitmap->h);
      break;
    }
    case RENDER_DEP_OBJECT:
      sig_mix(h,ref);
      break;
    }
  }
  return true;
}
/* The signature of replaying `node` onto `canvas` as it stands now. */
static bool render_replay_sig(struct dvm *vm,dvm_ref canvas,struct canvas_state *state,dvm_ref node,uint64_t *out)
{
  uint64_t h=UINT64_C(14695981039346656037);
  struct rt_bitmap *dst=canvas_bitmap_peek(vm,canvas);
  if(!dst) return false;
  for(size_t i=0; i<state->count; ++i) if(state->saved[i].layer) return false;
  float matrix[9];
  canvas_read_matrix(vm,canvas,matrix);
  for(int i=0; i<9; ++i) sig_mix_float(&h,matrix[i]);
  sig_mix(&h,state->clips);
  for(size_t i=0; i<state->clips; ++i) {
    const struct canvas_clip *clip=&state->clip[i];
    if(clip->mask) return false;
    sig_mix(&h,(uint32_t)clip->operation);
    sig_mix(&h,clip->simple);
    sig_mix(&h,clip->singular);
    for(int k=0; k<4; ++k) {
      sig_mix_float(&h,clip->bounds[k]);
      sig_mix_float(&h,clip->rect[k]);
    }
    for(int k=0; k<9; ++k) sig_mix_float(&h,clip->inverse[k]);
  }
  sig_mix(&h,((uint64_t)(uint32_t)dst->w<<32)|(uint32_t)dst->h);
  if(!render_node_sig(vm,node,0,&h)) return false;
  *out=h;
  return true;
}
static bool canvas_draw_render_node(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  struct canvas_state *state=canvas_state(vm,self);
  const dvm_ref node=args[0].l;
  const bool top=state && node && state->tracking && !state->replay_depth;
  uint64_t sig=0;
  bool sig_ok=false;
  if(top && !state->direct_ops && !state->replays) sig_ok=render_replay_sig(vm,self,state,node,&sig);
  if(sig_ok && state->defer_clear && state->last_sig_ok && state->last_sig==sig) {
    struct rt_bitmap *bitmap=canvas_bitmap_peek(vm,self);
    if(bitmap && bitmap==state->last_dst && bitmap->gen==state->last_gen) {
      /* The bitmap still holds exactly what this replay would draw. */
      state->defer_clear=false;
      state->cur_sig=sig;
      state->cur_sig_ok=true;
      ++state->replays;
      RETV();
    }
  }
  if(state) ++state->replay_depth;
  const bool good=canvas_replay_render_node(vm,self,args,nargs,out);
  if(state) {
    --state->replay_depth;
    if(top) {
      ++state->replays;
      state->cur_sig=sig;
      state->cur_sig_ok=sig_ok;
    }
  }
  return good;
}
static const struct rt_method rt_render_node[]= {
  M("getMatrix","(Landroid/graphics/Matrix;)V",render_node_transform),
  M("hasIdentityMatrix","()Z",render_node_transform),
  M("resetPivot","()Z",render_node_transform),
  M("isPivotExplicitlySet","()Z",render_node_transform),
  M("setTranslationX","(F)Z",render_node_transform),
  M("getTranslationX","()F",render_node_transform),
  M("setTranslationY","(F)Z",render_node_transform),
  M("getTranslationY","()F",render_node_transform),
  M("setTranslationZ","(F)Z",render_node_transform),
  M("getTranslationZ","()F",render_node_transform),
  M("setElevation","(F)Z",render_node_transform),
  M("getElevation","()F",render_node_transform),
  M("setScaleX","(F)Z",render_node_transform),
  M("getScaleX","()F",render_node_transform),
  M("setScaleY","(F)Z",render_node_transform),
  M("getScaleY","()F",render_node_transform),
  M("setRotationZ","(F)Z",render_node_transform),
  M("getRotationZ","()F",render_node_transform),
  M("setPivotX","(F)Z",render_node_transform),
  M("getPivotX","()F",render_node_transform),
  M("setPivotY","(F)Z",render_node_transform),
  M("getPivotY","()F",render_node_transform),
  M("<init>","(Ljava/lang/String;)V",render_node_init),
  M("setPosition","(IIII)Z",render_node_position),
  M("setClipToBounds","(Z)Z",render_node_clip),
  M("setAlpha","(F)Z",render_node_alpha),
  M("getAlpha","()F",render_node_alpha),
  M("beginRecording","()Landroid/graphics/RecordingCanvas;",render_node_record),
  M("beginRecording","(II)Landroid/graphics/RecordingCanvas;",render_node_record),
  M("endRecording","()V",render_node_record),
  M("hasDisplayList","()Z",render_node_record),
  M("discardDisplayList","()V",render_node_record),M_END
};



/* View.draw's background, content, children and foreground are distinct
 * paint stages. The scroll offset applies to content and children. */
/* View drawing can target a Compose layer's display list. Its transforms must
 * be replayed alongside the clips and paint operations they apply to. */
static bool view_draw_matrix(struct dvm *vm,dvm_ref canvas,const float matrix[9])
{
  struct canvas_state *state=canvas_state(vm,canvas);
  if (!state || !state->recording) return canvas_write_matrix(vm,canvas,matrix);
  union dvm_value value={.l=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Matrix"))},ignored={0};
  float *values=matrix_values(vm,value.l);
  if (!values) return false;
  memcpy(values,matrix,9*sizeof *values);
  return am_vcall(vm,canvas,"setMatrix","(Landroid/graphics/Matrix;)V",&value,1,&ignored);
}

static bool view_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                      int nargs,union dvm_value *out)
{
  (void)nargs;
  dvm_ref canvas=ARG(0).l;
  if (!canvas) {
    dvm__throw(vm,"java/lang/NullPointerException","canvas");
    return false;
  }
  const struct ui_node *node=ui_node(vm,self);
  int32_t width=node ? node->w : ui_int(vm,self,"right")-ui_int(vm,self,"left");
  int32_t height=node ? node->h : ui_int(vm,self,"bottom")-ui_int(vm,self,"top");
  if (ui_is_a(vm,self,"android/view/SurfaceView") || ui_is_a(vm,self,"android/view/TextureView")) {
    const bool texture=ui_is_a(vm,self,"android/view/TextureView");
    if (texture) {
      union dvm_value hardware={0};
      if (!am_vcall(vm,canvas,"isHardwareAccelerated","()Z",NULL,0,&hardware)) return false;
      if (!hardware.i) RETV();
    }
    if (texture && !texture_view_prepare(vm,self,true)) return false;
    dvm_ref holder=texture ? 0 : ui_obj(vm,self,"holder","Landroid/view/SurfaceHolder;");
    dvm_ref surface=texture ? ui_obj(vm,self,"textureSurface","Landroid/view/Surface;") :
        ui_obj(vm,holder,"surface","Landroid/view/Surface;");
    dvm_ref bitmap=ui_obj(vm,surface,"bufferBitmap","Landroid/graphics/Bitmap;");
    if (bitmap || !texture) {
      dvm_ref rect=ui_obj(vm,surface,"bufferRect","Landroid/graphics/Rect;");
      if (!rect) {
        rect=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Rect"));
        if (!rect) return false;
        (void)(dvm_set_field)(vm,surface,"bufferRect","Landroid/graphics/Rect;",(union dvm_value) {
          .l=rect
        });
      }
      rt_set_int(vm,rect,"left",0);
      rt_set_int(vm,rect,"top",0);
      rt_set_int(vm,rect,"right",width);
      rt_set_int(vm,rect,"bottom",height);
      /* Dispatch through Canvas: a RecordingCanvas must retain the video
       * Bitmap command, not attempt to rasterise into a nonexistent target. */
      union dvm_value saved={0},clip={.l=rect},clear[2]={{0},{0}},ignored={0};
      if (!dvm_get_static(vm,dvm_find_class(vm,"android/graphics/PorterDuff$Mode"),"CLEAR",
                          "Landroid/graphics/PorterDuff$Mode;",&clear[1]) ||
          !am_vcall(vm,canvas,"save","()I",NULL,0,&saved) ||
          !am_vcall(vm,canvas,"clipRect","(Landroid/graphics/Rect;)Z",&clip,1,&ignored) ||
          (!texture && !am_vcall(vm,canvas,"drawColor","(ILandroid/graphics/PorterDuff$Mode;)V",clear,2,&ignored))) return false;
      union dvm_value draw[]= {{.l=bitmap},{0},{.l=rect},{0}};
      dvm_ref transform=texture ? ui_obj(vm,self,"textureTransform","Landroid/graphics/Matrix;") : 0;
      union dvm_value transform_arg={.l=transform};
      if (transform && !am_vcall(vm,canvas,"concat","(Landroid/graphics/Matrix;)V",&transform_arg,1,&ignored)) return false;
      if ((bitmap && !am_vcall(vm,canvas,"drawBitmap","(Landroid/graphics/Bitmap;Landroid/graphics/Rect;Landroid/graphics/Rect;Landroid/graphics/Paint;)V",draw,4,out)) ||
          !am_vcall(vm,canvas,"restoreToCount","(I)V",&saved,1,&ignored)) return false;
    }
    if (texture) RETV();
  }
  dvm_ref bg=ui_obj(vm,self,"background","Landroid/graphics/drawable/Drawable;");
  if (bg) {
    union dvm_value bounds[]= {{.i=0},{.i=0},{.i=width},{.i=height}},ignored= {0},stateful= {0},state= {0};
    /* A background is told the view's state when that changes; a view drawn
     * before any refresh (the rows of a RecyclerView raster) has not been, so
     * a selector background would otherwise show no state at all. */
    if (am_vcall(vm,bg,"isStateful","()Z",NULL,0,&stateful) && stateful.i &&
        am_vcall(vm,self,"getDrawableState","()[I",NULL,0,&state) && state.l)
      (void)am_vcall(vm,bg,"setState","([I)Z",&state,1,&ignored);
    if (dvm_exception(vm)) return false;
    if (!am_vcall(vm,bg,"setBounds","(IIII)V",bounds,4,&ignored) ||
        !am_vcall(vm,bg,"draw","(Landroid/graphics/Canvas;)V",args,1,out)) return false;
  } else {
    int32_t color=ui_int(vm,self,"backgroundColor");
    if (color) {
      float rect[]= {0,0,(float)width,(float)height};
      if (!canvas_solid_rect(vm,canvas,rect,(uint32_t)color,out)) return false;
    }
  }
  float original[9],matrix[9],scroll[9]= {1,0,0,0,1,0,0,0,1};
  canvas_read_matrix(vm,canvas,original);
  scroll[2]=-(float)ui_int(vm,self,"scrollX");
  scroll[5]=-(float)ui_int(vm,self,"scrollY");
  mat_mul(matrix,original,scroll);
  const bool scrolled=scroll[2]!=0.f || scroll[5]!=0.f;
  if (scrolled && !view_draw_matrix(vm,canvas,matrix)) return false;
  bool good=true;
  if (!ui_int(vm,self,"willNotDraw"))
    good=am_vcall(vm,self,"onDraw","(Landroid/graphics/Canvas;)V",(union dvm_value *)args,1,out);
  if (good) good=am_vcall(vm,self,"dispatchDraw","(Landroid/graphics/Canvas;)V",(union dvm_value *)args,1,out);
  canvas_read_matrix(vm,canvas,matrix);
  if (memcmp(matrix,original,sizeof matrix) && !view_draw_matrix(vm,canvas,original)) return false;
  if (!good) return false;
  return am_vcall(vm,self,"onDrawForeground","(Landroid/graphics/Canvas;)V",(union dvm_value *)args,1,out);
}

/* While a ViewGroup's own picture is captured for the overlay, its children are
 * left out of it: each child is its own element of the document, and drawing it
 * here as well would show it twice. */
static bool g_ui_capture_without_children;

static bool vg_draw_child(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                          int nargs,union dvm_value *out)
{
  (void)nargs;
  if (g_ui_capture_without_children) {
    if (out) out->i=0;
    return true;
  }
  dvm_ref canvas=ARG(0).l,child=ARG(1).l;
  if (!canvas || !child) {
    dvm__throw(vm,"java/lang/NullPointerException","drawChild");
    return false;
  }
  /* View.draw(canvas,parent,time) returns continued Animation work, not
   * whether pixels were drawn. A static child must not sustain traversal. */
  dvm_ref animation=ui_obj(vm,child,"animation","Landroid/view/animation/Animation;");
  bool more=animation && !rt_get_int(vm,animation,"ended"),visible=true;
  struct canvas_state *state=canvas_state(vm,canvas);
  if (!state) return false;
  if (state->recording) {
    if (!recording_reserve(vm,state)) return false;
    struct render_command command={.kind=RENDER_CHILD,
                                   .args={{.l=child},{.l=self},ARG(2)}};
    canvas_read_matrix(vm,canvas,command.node_matrix);
    state->commands[state->command_count++]=command;
    RETI(more);
  }
  union dvm_value saved= {0},ignored= {0};
  if (!am_vcall(vm,canvas,"save","()I",NULL,0,&saved)) return false;
  float original[9],matrix[9],position[9]= {1,0,0,0,1,0,0,0,1};
  canvas_read_matrix(vm,canvas,original);
  const struct ui_node *node=ui_node(vm,child);
  position[2]=node ? node->x : ui_int(vm,child,"left");
  position[5]=node ? node->y : ui_int(vm,child,"top");
  mat_mul(matrix,original,position);
  union dvm_value child_matrix= {0};
  bool good=view_get_matrix(vm,child,NULL,0,&child_matrix);
  if (good && child_matrix.l) {
    const float *values=matrix_values(vm,child_matrix.l);
    if (!values) good=false;
    else mat_mul(matrix,matrix,values);
  }
  if (good) good=view_draw_matrix(vm,canvas,matrix);
  int width=node ? node->w : ui_int(vm,child,"right")-ui_int(vm,child,"left");
  int height=node ? node->h : ui_int(vm,child,"bottom")-ui_int(vm,child,"top");
  if (good && !ui_int(vm,self,"clipChildrenOff")) {
    union dvm_value clip[]= {{.i=0},{.i=0},{.i=width},{.i=height}};
    good=am_vcall(vm,canvas,"clipRect","(IIII)Z",clip,4,&ignored);
    visible=ignored.i!=0;
  }
  if (good) good=x_view_clip_to_outline(vm,child,canvas);
  bool trace=g_ui_draw_trace_budget!=0;
  uint32_t before=0;
  struct rt_bitmap *trace_bitmap=NULL;
  if(trace) {
    --g_ui_draw_trace_budget;
    trace_bitmap=bitmap_of(vm,ui_obj(vm,canvas,"bitmap","Landroid/graphics/Bitmap;"));
    if(trace_bitmap && trace_bitmap->px && trace_bitmap->w>0 && trace_bitmap->h>0)
      before=trace_bitmap->px[(size_t)(trace_bitmap->h/2)*trace_bitmap->w+trace_bitmap->w/2];
    int clip[4]= {0};
    struct canvas_state *state=canvas_state(vm,canvas);
    if(state && trace_bitmap) canvas_clip_limits(state,trace_bitmap,clip);
    fprintf(stderr,"[view-draw] begin p=%u %s c=%u %s id=%08x vis=%d box=%d,%d %dx%d visible=%d good=%d clip=%d,%d,%d,%d matrix=%g,%g,%g,%g,%g,%g,%g,%g,%g center=%08x\n",
            (unsigned)self,ui_class_simple_name(vm,self),(unsigned)child,ui_class_simple_name(vm,child),
            (unsigned)ui_int(vm,child,"id"),ui_int(vm,child,"visibility"),node ? node->x : 0,node ? node->y : 0,
            node ? node->w : 0,node ? node->h : 0,visible,good,clip[0],clip[1],clip[2],clip[3],
            matrix[0],matrix[1],matrix[2],matrix[3],matrix[4],matrix[5],matrix[6],matrix[7],matrix[8],before);
  }
  union dvm_value argument= {.l=canvas};
  const float alpha=view_composite_alpha(vm,child);
  if (good && (visible || more) && alpha>0.f) {
    /* View alpha applies to the completed child, including overlapping
     * background, content and descendants. The outer restore composites it. */
    if (alpha<1.f) {
      union dvm_value layer[]= {{.f=0},{.f=0},{.f=(float)width},{.f=(float)height},
                                {.i=(int32_t)(alpha*255.f)}};
      good=am_vcall(vm,canvas,"saveLayerAlpha","(FFFFI)I",layer,5,&ignored);
    }
    /* A retained child remains a texture even when its parent interleaves it
     * with Canvas drawing. Reuse the same invalidation-based capture rather
     * than walking and drawing that child's whole app subtree again. */
    bool captured=false;
    if (good && g_ui_building && !more && ui_capture_draws_children(vm,child)) {
      const char *picture=ui_capture_custom_view(vm,child);
      if (dvm_exception(vm)) good=false;
      dvm_ref pixels=ui_obj(vm,child,"drawingBitmap","Landroid/graphics/Bitmap;");
      if (good && picture && pixels) {
        const float identity[9]={1,0,0,0,1,0,0,0,1};
        good=canvas_draw_bitmap_with(vm,canvas,pixels,0,0,0,identity,0,false,&ignored);
        captured=true;
      }
    }
    if (good && !captured) good=am_vcall(vm,child,"draw","(Landroid/graphics/Canvas;)V",&argument,1,&ignored);
  }
  if(trace) {
    uint32_t after=0;
    if(trace_bitmap && trace_bitmap->px && trace_bitmap->w>0 && trace_bitmap->h>0)
      after=trace_bitmap->px[(size_t)(trace_bitmap->h/2)*trace_bitmap->w+trace_bitmap->w/2];
    fprintf(stderr,"[view-draw] end p=%u c=%u good=%d center=%08x -> %08x\n",(unsigned)self,(unsigned)child,good,before,after);
  }
  /* Restore host Canvas state even if an app drawing callback throws. */
  dvm_ref raised=vm->exception;
  if (raised) {
    dvm_pin(vm,raised);
    dvm_clear_exception(vm);
  }
  bool restored=am_vcall(vm,canvas,"restoreToCount","(I)V",&saved,1,&ignored);
  if (raised) {
    vm->exception=raised;
    dvm_unpin(vm,raised);
  }
  if (!good || !restored) return false;
  /* The legacy animation owns its next invalidation. An override of
   * ViewGroup.drawChild can return true without drawing the child here. */
  if (more && !view_invalidate_frame(vm,self,NULL,0,&ignored)) return false;
  RETI(more);
}

static bool vg_dispatch_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                             int nargs,union dvm_value *out)
{
  (void)nargs;
  struct rt_list *list=list_of(vm,view_children(vm,self,false));
  uint32_t count=list ? list->size : 0;
  dvm_ref local[16];
  dvm_ref *children=count<=sizeof local/sizeof *local ? local : malloc((size_t)count*sizeof *children);
  if (!children) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","draw children");
    return false;
  }
  for(uint32_t i=0; i<count; ++i) {
    children[i]=list->items[i];
    dvm_pin(vm,children[i]);
  }
  dvm_ref canvas=ARG(0).l, recorder=0;
  struct canvas_state *state=canvas_state(vm,canvas);
  bool record=state && state->recording;
  union dvm_value accelerated={0};
  if (!record) {
    (void)canvas_is_accelerated(vm,canvas,NULL,0,&accelerated);
    if (accelerated.i) {
      for (uint32_t i=0; i<count && !record; ++i) record=ui_view_z(vm,children[i])!=0.f;
    }
  }
  if (!record && !accelerated.i) ui_z_sort(vm,self,children,count);
  bool good=true;
  union dvm_value saved= {0},ignored= {0};
  good=am_vcall(vm,ARG(0).l,"save","()I",NULL,0,&saved);
  if (good && !ui_int(vm,self,"clipPaddingOff")) {
    const struct ui_node *node=ui_node(vm,self);
    int width=node ? node->w : ui_int(vm,self,"right")-ui_int(vm,self,"left");
    int height=node ? node->h : ui_int(vm,self,"bottom")-ui_int(vm,self,"top");
    int32_t pad[4];
    ui_pad(vm,self,pad);
    if (pad[0] || pad[1] || pad[2] || pad[3]) {
      int sx=ui_int(vm,self,"scrollX"),sy=ui_int(vm,self,"scrollY");
      union dvm_value clip[]= {{.i=pad[0]+sx},{.i=pad[1]+sy},
        {.i=width-pad[2]+sx},{.i=height-pad[3]+sy}
      };
      good=am_vcall(vm,ARG(0).l,"clipRect","(IIII)Z",clip,4,&ignored);
    }
  }
  dvm_ref draw_canvas=canvas;
  if (good && record && !state->recording) {
    struct rt_bitmap *target=canvas_bitmap_peek(vm,canvas);
    recorder=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/RecordingCanvas"));
    struct canvas_state *commands=canvas_state(vm,recorder);
    if (!commands || !target) good=false;
    else {
      commands->viewport_width=target->w;
      commands->viewport_height=target->h;
      commands->recording=commands->recording_active=true;
      draw_canvas=recorder;
    }
  }
  if (good && record) good=am_vcall(vm,draw_canvas,"enableZ","()V",NULL,0,&ignored);
  for(uint32_t i=0; good && i<count; ++i) {
    uint32_t index=i;
    if (ui_int(vm,self,"childrenDrawingOrderEnabled")) {
      union dvm_value order[]= {{.i=(int32_t)count},{.i=(int32_t)i}},result= {0};
      good=am_vcall(vm,self,"getChildDrawingOrder","(II)I",order,2,&result);
      if (!good) break;
      if (result.i<0 || (uint32_t)result.i>=count) {
        dvm__throw(vm,"java/lang/IndexOutOfBoundsException","child drawing order");
        good=false;
        break;
      }
      index=(uint32_t)result.i;
    }
    if (!children[index] || ui_int(vm,children[index],"visibility")!=0) continue;
    union dvm_value draw[]= {{.l=draw_canvas},{.l=children[index]},{.j=sysclock_ms(CLOCK_MONOTONIC)}};
    good=am_vcall(vm,self,"drawChild","(Landroid/graphics/Canvas;Landroid/view/View;J)Z",draw,3,&ignored);
  }
  if (good && record) good=am_vcall(vm,draw_canvas,"disableZ","()V",NULL,0,&ignored);
  if (recorder) {
    struct canvas_state *commands=canvas_state(vm,recorder);
    if (good) {
      float base[9];
      canvas_read_matrix(vm,canvas,base);
      commands->recording_active=false;
      good=canvas_replay_commands(vm,canvas,commands,base,saved.i);
    }
    recording_discard(vm,recorder);
    dvm__discard_temporary(vm,recorder);
  }
  for(uint32_t i=0; i<count; ++i) dvm_unpin(vm,children[i]);
  if (children!=local) free(children);
  dvm_ref raised=vm->exception;
  if (raised) {
    dvm_pin(vm,raised);
    dvm_clear_exception(vm);
  }
  bool restored=!saved.i || am_vcall(vm,ARG(0).l,"restoreToCount","(I)V",&saved,1,&ignored);
  if (raised) {
    vm->exception=raised;
    dvm_unpin(vm,raised);
  }
  if (!good || !restored) return false;
  RETV();
}

static uint32_t gd_sample(const uint32_t *,uint32_t,const float *,float,uint32_t);
static uint32_t vector_gradient_sample(const struct vector_gradient *g,float x,float y)
{
  float t;
  if(g->type==1) t=hypotf(x-g->cx,y-g->cy)/g->radius;
  else if(g->type==2) {
    t=atan2f(y-g->cy,x-g->cx)/(float)(2*M_PI);
    if(t<0) t+=1;
  }
  else {
    float dx=g->x1-g->x0,dy=g->y1-g->y0,length=dx*dx+dy*dy;
    t=length>0 ? ((x-g->x0)*dx+(y-g->y0)*dy)/length : 1;
  }
  if(g->tile==1) t-=floorf(t);
  else if(g->tile==2) {
    t=fmodf(t,2);
    if(t<0) t+=2;
    if(t>1) t=2-t;
  }
  return gd_sample(g->colors,(uint32_t)g->count,g->positions,t,0);
}
static unsigned vector_alpha_byte(float value)
{
  return (unsigned)floorf(fmaxf(0,fminf(1,value))*255+.5f);
}
static bool vector_render_nodes(const struct vector_node *node,int width,int height,
                                const float group[9],const float viewport[9],float viewport_scale,
                                const unsigned char *inherited_clip,uint32_t *pixels)
{
  size_t count=(size_t)width*height;
  unsigned char *clip=NULL;
  for(; node; node=node->next) {
    if(!node->kind) {
      float nested[9];
      mat_mul(nested,group,node->matrix);
      if(!vector_render_nodes(node->children,width,height,nested,viewport,viewport_scale,
                              clip ? clip : inherited_clip,pixels)) {
        free(clip);
        return false;
      }
      continue;
    }
    float matrix[9];
    mat_mul(matrix,viewport,group);
    if(node->kind==2) {
      unsigned char *mask=luna_path_mask(&node->path,width,height,matrix,0,0,0,0,4,false);
      if(!mask) {
        free(clip);
        return false;
      }
      if(!clip) {
        clip=malloc(count);
        if(!clip) {
          free(mask);
          return false;
        }
        if(inherited_clip) memcpy(clip,inherited_clip,count);
        else memset(clip,255,count);
      }
      for(size_t i=0; i<count; ++i) clip[i]=(unsigned char)((clip[i]*mask[4*i+3]+127)/255);
      free(mask);
      continue;
    }
    luna_path trimmed= {.fill=node->path.fill};
    const luna_path *path=&node->path;
    if(node->trim_start!=0 || node->trim_end!=1) {
      if(!luna_path_trim(&trimmed,path,node->trim_start,node->trim_end,node->trim_offset)) {
        free(clip);
        luna_path_clear(&trimmed,true);
        return false;
      }
      path=&trimmed;
    }
    /* Android's vector stroke scale is |cross(Mx,My)|/max(|Mx|,|My|),
     * multiplied by the smaller viewport scale. It is not an axis average. */
    float maximum=fmaxf(hypotf(group[0],group[3]),hypotf(group[1],group[4]));
    float stroke_scale=maximum>0 ? fabsf(group[0]*group[4]-group[1]*group[3])/maximum*viewport_scale : 0;
    for(int pass=0; pass<2; ++pass) {
      uint32_t color=pass ? node->stroke : node->fill;
      const struct vector_gradient *gradient=pass ? node->stroke_gradient : node->fill_gradient;
      unsigned alpha=vector_alpha_byte(pass ? node->stroke_alpha : node->fill_alpha);
      if((!gradient && !(color>>24)) || !alpha || (pass && !(node->stroke_width>0 && stroke_scale>0))) continue;
      float shader_inverse[9];
      if(gradient && !mat_invert(matrix,shader_inverse)) continue;
      unsigned char *mask=luna_path_mask(path,width,height,matrix,pass,node->stroke_width*stroke_scale,
                                         node->cap,node->join,node->miter,true);
      if(!mask) {
        free(clip);
        luna_path_clear(&trimmed,true);
        return false;
      }
      const unsigned char *active_clip=clip ? clip : inherited_clip;
      for(size_t i=0; i<count; ++i) {
        unsigned coverage=mask[4*i+3];
        if(active_clip) coverage=(coverage*active_clip[i]+127)/255;
        if(!coverage) continue;
        uint32_t sample=color;
        if(gradient) {
          float x,y;
          mat_map(shader_inverse,(float)(i%(size_t)width)+.5f,(float)(i/(size_t)width)+.5f,&x,&y);
          sample=vector_gradient_sample(gradient,x,y);
        }
        sample=(sample&0xffffffu)|((((sample>>24)*alpha+127)/255)<<24);
        uint32_t source=(sample&0xffffffu)|((((sample>>24)*coverage+127)/255)<<24);
        pixels[i]=canvas_src_over(source,pixels[i],false);
      }
      free(mask);
    }
    luna_path_clear(&trimmed,true);
  }
  free(clip);
  return true;
}
static bool vector_property(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  struct vector_data *vector=vector_of(vm,self);
  const char *name=builtin_name(vm);
  if(dvm_streq(name,"<init>")) {
    if(!vector) {
      vector=calloc(1,sizeof *vector);
      if(!vector) {
        dvm__throw(vm,"java/lang/OutOfMemoryError","Vector");
        return false;
      }
      if (!vector_attach(vm,self,vector)) return false;
      vector->alpha=1;
      vector->width=vector->height=-1;
    }
    return drawable_init(vm,self,NULL,0,out);
  }
  if(dvm_streq(name,"getIntrinsicWidth") || dvm_streq(name,"getIntrinsicHeight")) {
    int value=vector ? (dvm_streq(name,"getIntrinsicWidth") ? vector->width : vector->height) : -1;
    int target=ui_int(vm,self,"vectorDensity");
    if (vector && value>0 && target>0 && vector->density>0)
      value=(int)(((int64_t)value*target+vector->density/2)/vector->density);
    RETI(value);
  }
  if(dvm_streq(name,"getAlpha")) RETI(vector ? (int)(fmaxf(0,fminf(1,vector->alpha))*255) : 255);
  if(dvm_streq(name,"setAlpha")) {
    if(vector) vector->alpha=fmaxf(0,fminf(1,ARG(0).i/255.f));
    ui_invalidate();
    RETV();
  }
  if(dvm_streq(name,"isAutoMirrored")) RETI(vector && vector->mirrored);
  if(dvm_streq(name,"setAutoMirrored")) {
    if(vector) vector->mirrored=ARG(0).i!=0;
    ui_invalidate();
    RETV();
  }
  if(dvm_streq(name,"setTint")) {
    if(vector) {
      vector->tint=true;
      vector->tint_color=ARG(0).u;
    }
    (void)(dvm_set_field)(vm,vector_state_ref(vm,self),"vectorTint","Landroid/content/res/ColorStateList;",(union dvm_value) {
      0
    });
  } else if(dvm_streq(name,"setTintList")) {
    if(vector) vector->tint=ARG(0).l!=0;
    (void)(dvm_set_field)(vm,vector_state_ref(vm,self),"vectorTint","Landroid/content/res/ColorStateList;",ARG(0));
  } else if(dvm_streq(name,"setTintMode")) {
    (void)(dvm_set_field)(vm,vector_state_ref(vm,self),"vectorTintMode","Landroid/graphics/PorterDuff$Mode;",ARG(0));
  }
  ui_invalidate();
  RETV();
}
static bool vector_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  struct vector_data *vector=vector_of(vm,self);
  if(!vector || !vector->root.children) RETV();
  dvm_ref bounds=ui_obj(vm,self,"bounds","Landroid/graphics/Rect;");
  if(!bounds) RETV();
  int left=ui_int(vm,bounds,"left"),top=ui_int(vm,bounds,"top");
  int width=ui_int(vm,bounds,"right")-left,height=ui_int(vm,bounds,"bottom")-top;
  if(width<=0 || height<=0) RETV();
  float current[9];
  canvas_read_matrix(vm,ARG(0).l,current);
  float sx=fabsf(current[0]),sy=fabsf(current[4]);
  if(current[1]!=0 || current[3]!=0) sx=sy=1; /* AOSP cache sizing for skew/rotation. */
  int cache_w=(int)fminf(2048,ceilf(width*sx)),cache_h=(int)fminf(2048,ceilf(height*sy));
  if(cache_w<=0 || cache_h<=0) RETV();
  dvm_ref cached=ui_obj(vm,self,"vectorCache","Landroid/graphics/Bitmap;");
  struct rt_bitmap *bitmap=bitmap_of(vm,cached);
  if(!bitmap || bitmap->w!=cache_w || bitmap->h!=cache_h || bitmap->recycled) {
    cached=bitmap_new(vm,cache_w,cache_h);
    if(!cached) return false;
    (void)(dvm_set_field)(vm,self,"vectorCache","Landroid/graphics/Bitmap;",(union dvm_value) {
      .l=cached
    });
    bitmap=bitmap_of(vm,cached);
    bitmap->density=0;
    bitmap->is_mutable=true;
    const float identity[]= {1,0,0,0,1,0,0,0,1};
    float viewport[]= {cache_w/vector->viewport_width,0,0,0,cache_h/vector->viewport_height,0,0,0,1};
    if(!vector_render_nodes(vector->root.children,cache_w,cache_h,identity,viewport,
                            fminf(viewport[0],viewport[4]),NULL,bitmap->px)) {
      (void)(dvm_set_field)(vm,self,"vectorCache","Landroid/graphics/Bitmap;",(union dvm_value) {
        0
      });
      dvm__throw(vm,"java/lang/OutOfMemoryError","Vector raster");
      return false;
    }
    ++bitmap->gen;
  }
  /* Tint/filter affect the completed vector, rather than each overlapping path. */
  union dvm_value tint_list= {0},mode= {0},filter= {0};
  (dvm_get_field)(vm,self,"colorFilter","Landroid/graphics/ColorFilter;",&filter);
  (void)(dvm_get_field)(vm,vector_state_ref(vm,self),"vectorTint","Landroid/content/res/ColorStateList;",&tint_list);
  (void)(dvm_get_field)(vm,vector_state_ref(vm,self),"vectorTintMode","Landroid/graphics/PorterDuff$Mode;",&mode);
  uint32_t tint=vector->tint_color;
  if(tint_list.l) {
    dvm_ref states=ui_obj(vm,self,"stateSet","[I");
    struct dvm_object *array=states ? dvm__obj(vm,states) : NULL;
    union dvm_value def= {0};
    (void)(dvm_get_field)(vm,tint_list.l,"color","I",&def);
    tint=(uint32_t)color_state_lookup(vm,tint_list.l,array ? array->data : NULL,array ? array->length : 0,def.i);
  }
  if(vector->tint && !filter.l && mode.l && path_enum_ordinal(vm,mode.l)!=5) {
    dvm__throw(vm,"java/lang/UnsupportedOperationException","Vector tint mode");
    return false;
  }
  dvm_ref shown=cached;
  if(vector->tint && !filter.l) {
    shown=ui_obj(vm,self,"vectorTintCache","Landroid/graphics/Bitmap;");
    struct rt_bitmap *tinted=bitmap_of(vm,shown);
    if(!tinted || tinted->w!=cache_w || tinted->h!=cache_h || tinted->recycled) {
      shown=bitmap_new(vm,cache_w,cache_h);
      if(!shown) return false;
      (void)(dvm_set_field)(vm,self,"vectorTintCache","Landroid/graphics/Bitmap;",(union dvm_value) {
        .l=shown
      });
      tinted=bitmap_of(vm,shown);
      tinted->is_mutable=true;
      tinted->density=0;
      rt_set_int(vm,self,"vectorTintGeneration",0);
    }
    if((unsigned)ui_int(vm,self,"vectorTintGeneration")!=bitmap->gen || (uint32_t)ui_int(vm,self,"vectorTintColor")!=tint) {
      for(size_t i=0; i<(size_t)cache_w*cache_h; ++i)
        tinted->px[i]=(tint&0xffffffu)|((((tint>>24)*(bitmap->px[i]>>24)+127)/255)<<24);
      rt_set_int(vm,self,"vectorTintGeneration",(int32_t)bitmap->gen);
      ++tinted->gen;
      rt_set_int(vm,self,"vectorTintColor",(int32_t)tint);
    }
  }
  dvm_ref paint=ui_obj(vm,self,"vectorPaint","Landroid/graphics/Paint;");
  if(!paint) {
    paint=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Paint"));
    if(!paint) return false;
    (void)(dvm_set_field)(vm,self,"vectorPaint","Landroid/graphics/Paint;",(union dvm_value) {
      .l=paint
    });
    union dvm_value flags= {.i=2},ignored= {0};
    if(!paint_init(vm,paint,&flags,1,&ignored)) return false;
  }
  union dvm_value alpha= {.i=(int)vector_alpha_byte(vector->alpha)},ignored= {0};
  if(!paint_alpha(vm,paint,&alpha,1,&ignored)) return false;
  (dvm_set_field)(vm,paint,"colorFilter","Landroid/graphics/ColorFilter;",filter);
  dvm_ref transform=ui_obj(vm,self,"vectorMatrix","Landroid/graphics/Matrix;");
  if(!transform) {
    transform=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Matrix"));
    if(!transform) return false;
    (void)(dvm_set_field)(vm,self,"vectorMatrix","Landroid/graphics/Matrix;",(union dvm_value) {
      .l=transform
    });
  }
  float *matrix=matrix_values(vm,transform);
  if(!matrix) return false;
  const float placed[]= {width/(float)cache_w,0,(float)left,0,height/(float)cache_h,(float)top,0,0,1};
  memcpy(matrix,placed,sizeof placed);
  if(vector->mirrored && ui_int(vm,self,"layoutDirection")==1) {
    matrix[0]=-matrix[0];
    matrix[2]=left+width;
  }
  union dvm_value draw[]= {{.l=shown},{.l=transform},{.l=paint}};
  return am_vcall(vm,ARG(0).l,"drawBitmap","(Landroid/graphics/Bitmap;Landroid/graphics/Matrix;Landroid/graphics/Paint;)V",draw,3,out);
}
static bool vector_constant_state(struct dvm *vm,dvm_ref self,
                                  const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(vector_state_ref(vm,self));
}

static bool vector_mutate(struct dvm *vm,dvm_ref self,
                          const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct vector_data *source=vector_of(vm,self);
  if (source && !ui_int(vm,self,"vectorMutated")) {
    dvm_ref old=vector_state_ref(vm,self);
    dvm_pin(vm,old);
    struct vector_data *copy=vector_copy(source);
    if (!copy) {
      dvm_unpin(vm,old);
      dvm__throw(vm,"java/lang/OutOfMemoryError","Vector state copy");
      return false;
    }
    int density=source->density;
    if (!vector_attach(vm,self,copy)) {
      dvm_unpin(vm,old);
      return false;
    }
    copy->density=density;
    const char *names[]= {"vectorTint","vectorTintMode"};
    const char *sigs[]= {"Landroid/content/res/ColorStateList;","Landroid/graphics/PorterDuff$Mode;"};
    for (int i=0; i<2; ++i) {
      union dvm_value value= {0};
      (dvm_get_field)(vm,old,names[i],sigs[i],&value);
      (dvm_set_field)(vm,vector_state_ref(vm,self),names[i],sigs[i],value);
    }
    dvm_unpin(vm,old);
    rt_set_int(vm,self,"vectorMutated",1);
  }
  RETL(self);
}

static bool vector_new_drawable(struct dvm *vm,dvm_ref self,
                                const union dvm_value *args,int nargs,union dvm_value *out)
{
  dvm_ref drawable=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/drawable/VectorDrawable"));
  if (!drawable) return false;
  dvm_pin(vm,drawable);
  bool good=(dvm_set_field)(vm,drawable,"vectorState","Landroid/graphics/drawable/VectorDrawable$VectorDrawableState;",
  (union dvm_value) {
    .l=self
  });
  if (good && nargs>0 && ARG(0).l) {
    union dvm_value metrics= {0};
    good=am_vcall(vm,ARG(0).l,"getDisplayMetrics","()Landroid/util/DisplayMetrics;",NULL,0,&metrics);
    if (good && metrics.l) rt_set_int(vm,drawable,"vectorDensity",ui_int(vm,metrics.l,"densityDpi"));
  }
  if (good) good=drawable_init(vm,drawable,NULL,0,out);
  dvm_unpin(vm,drawable);
  if (!good) return false;
  RETL(drawable);
}
/* ConstantState's concrete overloads dispatch to the subclass factory. */
static bool drawable_state_new(struct dvm *vm,dvm_ref self,
                               const union dvm_value *args,int nargs,union dvm_value *out)
{
  if (nargs>1) return am_vcall(vm,self,"newDrawable","(Landroid/content/res/Resources;)Landroid/graphics/drawable/Drawable;",args,1,out);
  return am_vcall(vm,self,"newDrawable","()Landroid/graphics/drawable/Drawable;",NULL,0,out);
}
static const struct rt_method rt_drawable_constant_state[]= {
  {"newDrawable","()Landroid/graphics/drawable/Drawable;",NULL,DEX_ACC_PUBLIC|DEX_ACC_ABSTRACT},
  M("newDrawable","(Landroid/content/res/Resources;)Landroid/graphics/drawable/Drawable;",drawable_state_new),
  M("newDrawable","(Landroid/content/res/Resources;Landroid/content/res/Resources$Theme;)Landroid/graphics/drawable/Drawable;",drawable_state_new),
  M("<init>","()V",nop_void),M("getChangingConfigurations","()I",ret_zero),
  M("canApplyTheme","()Z",ret_false),M_END
};
static const struct rt_method rt_vector_state[]= {
  M("newDrawable","()Landroid/graphics/drawable/Drawable;",vector_new_drawable),
  M("newDrawable","(Landroid/content/res/Resources;)Landroid/graphics/drawable/Drawable;",vector_new_drawable),
  M("newDrawable","(Landroid/content/res/Resources;Landroid/content/res/Resources$Theme;)Landroid/graphics/drawable/Drawable;",vector_new_drawable),M_END
};
static const struct rt_field rt_vector_state_fields[]= {
  {"vectorTint","Landroid/content/res/ColorStateList;"},{"vectorTintMode","Landroid/graphics/PorterDuff$Mode;"},F_END
};

static const struct rt_method rt_vector_drawable[]= {
  M("getConstantState","()Landroid/graphics/drawable/Drawable$ConstantState;",vector_constant_state),
  M("mutate","()Landroid/graphics/drawable/Drawable;",vector_mutate),
  M("<init>","()V",vector_property),M("draw","(Landroid/graphics/Canvas;)V",vector_draw),
  M("getIntrinsicWidth","()I",vector_property),M("getIntrinsicHeight","()I",vector_property),
  M("getAlpha","()I",vector_property),M("setAlpha","(I)V",vector_property),
  M("setAutoMirrored","(Z)V",vector_property),M("isAutoMirrored","()Z",vector_property),
  M("setTint","(I)V",vector_property),M("setTintList","(Landroid/content/res/ColorStateList;)V",vector_property),
  M("setTintMode","(Landroid/graphics/PorterDuff$Mode;)V",vector_property),M_END
};
static const struct rt_field rt_vector_drawable_fields[]= {
  {"vectorCache","Landroid/graphics/Bitmap;"},{"vectorTintCache","Landroid/graphics/Bitmap;"},
  {"vectorPaint","Landroid/graphics/Paint;"},{"vectorMatrix","Landroid/graphics/Matrix;"},
  {"vectorState","Landroid/graphics/drawable/VectorDrawable$VectorDrawableState;"},
  {"vectorMutated","I"},{"vectorDensity","I"},{"vectorTintGeneration","I"},{"vectorTintColor","I"},F_END
};

/* ImageView placement follows configureBounds; endpoint rounding is Java's
 * floor(x + .5), including negative center/crop translations. */
static bool image_configure(struct dvm *vm,dvm_ref self,dvm_ref *drawable,
                            float matrix[9],bool *transformed)
{
  const float identity[9]= {1,0,0,0,1,0,0,0,1};
  memcpy(matrix,identity,sizeof identity);
  *transformed=false;
  union dvm_value d= {0},dw= {0},dh= {0},vw= {0},vh= {0},ignored= {0};
  if (!image_get_drawable(vm,self,NULL,0,&d)) return false;
  *drawable=d.l;
  if (!d.l) return true;
  if (!am_vcall(vm,d.l,"getIntrinsicWidth","()I",NULL,0,&dw) ||
      !am_vcall(vm,d.l,"getIntrinsicHeight","()I",NULL,0,&dh) ||
      !view_get_width(vm,self,NULL,0,&vw) || !view_get_height(vm,self,NULL,0,&vh)) return false;
  int32_t pad[4];
  ui_pad(vm,self,pad);
  int width=vw.i-pad[0]-pad[2],height=vh.i-pad[1]-pad[3];
  int type=rt_get_int(vm,self,"scaleType")-1;
  if (type<0) type=3;
  union dvm_value bounds[]= {{.i=0},{.i=0},{.i=dw.i},{.i=dh.i}};
  if (dw.i<=0 || dh.i<=0 || type==1) {
    bounds[2].i=width;
    bounds[3].i=height;
  }
  else if (type==0) {
    union dvm_value raw= {0};
    if (!image_matrix_storage(vm,self,NULL,0,&raw)) return false;
    const float *values=matrix_values(vm,raw.l);
    if (!values) return false;
    memcpy(matrix,values,9*sizeof *matrix);
  } else if (width!=dw.i || height!=dh.i) {
    float sx=(float)width/dw.i,sy=(float)height/dh.i;
    float scale=fminf(sx,sy),dx=0,dy=0;
    if (type==5) scale=1;
    else if (type==6) scale=fmaxf(sx,sy);
    else if (type==7) scale=fminf(1,scale);
    if (type>=5) {
      dx=floorf((width-dw.i*scale)*.5f+.5f);
      dy=floorf((height-dh.i*scale)*.5f+.5f);
    }
    else {
      float align=type==2 ? 0 : type==4 ? 1 : .5f;
      dx=(width-dw.i*scale)*align;
      dy=(height-dh.i*scale)*align;
    }
    matrix[0]=matrix[4]=scale;
    matrix[2]=dx;
    matrix[5]=dy;
  }
  if (!am_vcall(vm,d.l,"setBounds","(IIII)V",bounds,4,&ignored)) return false;
  for (int i=0; i<9; ++i) if (matrix[i]!=identity[i]) *transformed=true;
  if (type!=0 && transformed[0]) {
    union dvm_value raw= {0};
    if (!image_matrix_storage(vm,self,NULL,0,&raw)) return false;
    float *values=matrix_values(vm,raw.l);
    if (!values) return false;
    memcpy(values,matrix,9*sizeof *matrix);
  }
  return true;
}

static bool image_get_matrix(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                             int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  float matrix[9];
  bool transformed;
  dvm_ref drawable;
  if (!image_configure(vm,self,&drawable,matrix,&transformed)) return false;
  if (!transformed) {
    dvm_ref identity=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Matrix"));
    if (!identity) return false;
    RETL(identity);
  }
  return image_matrix_storage(vm,self,NULL,0,out);
}

static bool image_on_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                          int nargs,union dvm_value *out)
{
  (void)nargs;
  float matrix[9];
  bool transformed;
  dvm_ref drawable;
  if (!image_configure(vm,self,&drawable,matrix,&transformed)) return false;
  if (!drawable) RETV();
  union dvm_value intrinsic= {0};
  if (!am_vcall(vm,drawable,"getIntrinsicWidth","()I",NULL,0,&intrinsic)) return false;
  if (!intrinsic.i) RETV();
  if (!am_vcall(vm,drawable,"getIntrinsicHeight","()I",NULL,0,&intrinsic)) return false;
  if (!intrinsic.i) RETV();
  int32_t pad[4];
  ui_pad(vm,self,pad);
  if (!transformed && !pad[0] && !pad[1])
    return am_vcall(vm,drawable,"draw","(Landroid/graphics/Canvas;)V",args,1,out);
  union dvm_value saved= {0},ignored= {0};
  if (!am_vcall(vm,ARG(0).l,"save","()I",NULL,0,&saved)) return false;
  bool good=true;
  if (rt_get_int(vm,self,"cropToPadding")) {
    union dvm_value w= {0},h= {0};
    good=view_get_width(vm,self,NULL,0,&w) && view_get_height(vm,self,NULL,0,&h);
    int x=ui_int(vm,self,"scrollX"),y=ui_int(vm,self,"scrollY");
    union dvm_value clip[]= {{.i=x+pad[0]},{.i=y+pad[1]},{.i=x+w.i-pad[2]},{.i=y+h.i-pad[3]}};
    if (good) good=am_vcall(vm,ARG(0).l,"clipRect","(IIII)Z",clip,4,&ignored);
  }
  if (good && (pad[0] || pad[1])) {
    union dvm_value offset[]= {{.f=pad[0]},{.f=pad[1]}};
    good=am_vcall(vm,ARG(0).l,"translate","(FF)V",offset,2,&ignored);
  }
  if (good && transformed) {
    union dvm_value image_matrix= {0};
    good=image_matrix_storage(vm,self,NULL,0,&image_matrix) &&
         am_vcall(vm,ARG(0).l,"concat","(Landroid/graphics/Matrix;)V",&image_matrix,1,&ignored);
  }
  if (good) good=am_vcall(vm,drawable,"draw","(Landroid/graphics/Canvas;)V",args,1,out);
  dvm_ref raised=vm->exception;
  if (raised) {
    dvm_pin(vm,raised);
    dvm_clear_exception(vm);
  }
  bool restored=am_vcall(vm,ARG(0).l,"restoreToCount","(I)V",&saved,1,&ignored);
  if (raised) {
    vm->exception=raised;
    dvm_unpin(vm,raised);
  }
  return good && restored;
}

/* ImageView owns its matrix and invalidates only when the values change. */
static bool image_set_matrix(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)nargs;
  static const float identity[9]={1,0,0,0,1,0,0,0,1};
  union dvm_value matrix={0};
  if (!image_matrix_storage(vm,self,NULL,0,&matrix)) return false;
  const float *values=ARG(0).l ? matrix_values(vm,ARG(0).l) : identity;
  float *current=matrix_values(vm,matrix.l);
  if (!values || !current) return false;
  if (values==current) RETV();
  for (size_t i=0; i<9; ++i) {
    if (values[i]==current[i]) continue;
    memcpy(current,values,sizeof identity);
    return am_vcall(vm,self,"invalidate","()V",NULL,0,out);
  }
  RETV();
}

static const struct rt_method rt_image_view[] = {
  M("verifyDrawable","(Landroid/graphics/drawable/Drawable;)Z",image_verify_drawable),
  M("invalidateDrawable","(Landroid/graphics/drawable/Drawable;)V",image_invalidate_drawable),
  M("onDraw", "(Landroid/graphics/Canvas;)V", image_on_draw),
  M("getCropToPadding", "()Z", image_crop_padding),
  M("setCropToPadding", "(Z)V", image_crop_padding),
  M("onMeasure", "(II)V", widget_on_measure),
  M("<init>", "(Landroid/content/Context;Landroid/util/AttributeSet;I)V", view_init_context),
  M("setImageMatrix", "(Landroid/graphics/Matrix;)V", image_set_matrix),
  M("getImageMatrix", "()Landroid/graphics/Matrix;", image_get_matrix),
  M("setAdjustViewBounds", "(Z)V", nop_void),
  M("setScaleType", "(Landroid/widget/ImageView$ScaleType;)V",
  image_set_scale_type),
  M("getScaleType", "()Landroid/widget/ImageView$ScaleType;",
  image_get_scale_type),
  M("<init>", "(Landroid/content/Context;)V", view_init_context),
  M("<init>", "(Landroid/content/Context;Landroid/util/AttributeSet;)V",
  view_init_context),
  M("setImageBitmap", "(Landroid/graphics/Bitmap;)V", image_set_bitmap),
  M("setImageDrawable", "(Landroid/graphics/drawable/Drawable;)V", image_set_drawable),
  M("getDrawable", "()Landroid/graphics/drawable/Drawable;", image_get_drawable),
  M("setImageResource", "(I)V", image_set_resource),
  M("setEnabled", "(Z)V", view_set_enabled),
  M("isEnabled", "()Z", view_is_enabled),
  M_END,
};

static bool progress_bar_on_draw(struct dvm *vm,dvm_ref self,
                                 const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","canvas");
    return false;
  }
  if(!progress_bar_resize(vm,self)) return false;
  dvm_ref drawable=ui_obj(vm,self,rt_get_int(vm,self,"indeterminate") ?
                          "indeterminateDrawable" : "progressDrawable","Landroid/graphics/drawable/Drawable;");
  if(!drawable) RETV();
  union dvm_value saved= {0},ignored= {0},direction= {0},width= {0};
  if(!am_vcall(vm,ARG(0).l,"save","()I",NULL,0,&saved)) return false;
  bool good=am_vcall(vm,self,"getLayoutDirection","()I",NULL,0,&direction);
  bool mirror=direction.i==1 && rt_get_int(vm,self,"mirrorForRtl");
  if(good && mirror) good=view_get_width(vm,self,NULL,0,&width);
  union dvm_value shift[]= {{.f=mirror ? (float)progress_bar_int((int64_t)width.i-ui_int(vm,self,"paddingRight")) : (float)ui_int(vm,self,"paddingLeft")},
    {.f=(float)ui_int(vm,self,"paddingTop")}
  },scale[]= {{.f=-1},{.f=1}};
  if(good) good=am_vcall(vm,ARG(0).l,"translate","(FF)V",shift,2,&ignored);
  if(good && mirror) good=am_vcall(vm,ARG(0).l,"scale","(FF)V",scale,2,&ignored);
  if(good) good=am_vcall(vm,drawable,"draw","(Landroid/graphics/Canvas;)V",args,1,out);
  dvm_ref raised=vm->exception;
  if(raised) {
    dvm_pin(vm,raised);
    dvm_clear_exception(vm);
  }
  bool restored=am_vcall(vm,ARG(0).l,"restoreToCount","(I)V",&saved,1,&ignored);
  if(raised) {
    vm->exception=raised;
    dvm_unpin(vm,raised);
  }
  return good && restored;
}

/* A view that overrides draw/onDraw paints its own picture; dispatchDraw
 * alone is only the child pass. A Canvas-only ancestor of that kind must not
 * swallow a WebView, which the host browser paints outside the Canvas. */
static bool ui_subtree_has_live_webview(struct dvm *vm, dvm_ref view, unsigned depth)
{
  if (!view || depth > 48) return false;
  if (ui_int(vm, view, "visibility") == 0 &&
      ui_is_a(vm, view, "android/webkit/WebView")) return true;
  dvm_ref kids = ui_obj(vm, view, "children", "Ljava/util/List;");
  struct rt_list *l = kids ? list_of(vm, kids) : NULL;
  for (uint32_t i = 0; l && i < l->size; ++i)
    if (ui_subtree_has_live_webview(vm, l->items[i], depth + 1)) return true;
  return false;
}

static bool ui_view_paints_own_canvas(struct dvm *vm, dvm_ref view)
{
  struct dvm_class *cls = dvm_object_class(vm, view);
  static const char *const hooks[] = {"draw", "onDraw"};
  for (size_t i = 0; i < sizeof hooks / sizeof *hooks; ++i) {
    struct dvm_method *m = cls ? dvm_find_method(vm, cls, hooks[i],
                                                 "(Landroid/graphics/Canvas;)V") : NULL;
    if (m && m->has_code) return true;
  }
  return false;
}

/* Host widgets retain their existing rendering. A guest draw override owns
 * its subtree: call the real View pipeline and publish its resulting pixels. */
static const char *ui_capture_custom_view(struct dvm *vm,dvm_ref view)
{
  struct dvm_class *cls=dvm_object_class(vm,view);
  const char *hooks[]= {"draw","onDraw","dispatchDraw"};
  /* TextView measures shaped Layout runs. Publish that same Canvas picture:
   * emitting an HTML label would shape and wrap the text a second time. */
  const bool text_view=ui_is_a(vm,view,"android/widget/TextView");
  dvm_ref background=ui_obj(vm,view,"background","Landroid/graphics/drawable/Drawable;");
  /* Wrapper backgrounds use the child's Drawable bounds and draw method.
   * Render them through Canvas so insets and guest drawing are preserved. */
  const bool wrapped_background=background && ui_is_a(vm,background,"android/graphics/drawable/DrawableWrapper");
  bool custom=text_view || wrapped_background;
  /* A Drawable supplied directly has no resource path for the HTML image
   * shortcut. Render non-bitmap ImageView content through onDraw, including
   * vectors, selectors and their state/tint/scale transforms. */
  if (ui_is_a(vm,view,"android/widget/ImageView")) {
    dvm_ref drawable=ui_obj(vm,view,"drawable","Landroid/graphics/drawable/Drawable;");
    if (background || (drawable && !ui_obj(vm,drawable,"bitmap","Landroid/graphics/Bitmap;"))) custom=true;
  }
  for(size_t i=0; i<sizeof hooks/sizeof *hooks; ++i) {
    struct dvm_method *m=cls ? dvm_find_method(vm,cls,hooks[i],"(Landroid/graphics/Canvas;)V") : NULL;
    if (m && m->has_code) custom=true;
  }
  /* ProgressBar renders its Drawable through the same View/Canvas pipeline. */
  if(ui_is_a(vm,view,"android/widget/ProgressBar") || ui_is_a(vm,view,"android/view/TextureView")) custom=true;
  if (ui_is_a(vm,view,"android/view/SurfaceView")) {
    dvm_ref holder=ui_obj(vm,view,"holder","Landroid/view/SurfaceHolder;");
    dvm_ref surface=ui_obj(vm,holder,"surface","Landroid/view/Surface;");
    if (ui_obj(vm,surface,"bufferBitmap","Landroid/graphics/Bitmap;")) custom=true;
  }
  /* A view that draws itself in app code owns the Android contract: its picture
   * changes only after invalidate(). Built-in widgets drawn through the same
   * path (ProgressBar, a video surface) change by their setters, which do not
   * all say so on the view, so they are always redrawn. */
  bool app_draw=text_view || wrapped_background;
  for(size_t i=0; i<sizeof hooks/sizeof *hooks && !app_draw; ++i) {
    struct dvm_method *m=cls ? dvm_find_method(vm,cls,hooks[i],"(Landroid/graphics/Canvas;)V") : NULL;
    app_draw=m && m->has_code;
  }
  if(ui_is_a(vm,view,"android/widget/ProgressBar") || ui_is_a(vm,view,"android/view/SurfaceView")) app_draw=false;
  const struct ui_node *node=ui_node(vm,view);
  if (!custom || !node || node->w<=0 || node->h<=0 || ui_int(vm,view,"visibility")) return NULL;
  if (!ui_view_paints_own_canvas(vm, view) &&
      ui_subtree_has_live_webview(vm, view, 0)) return NULL;
  if (ui_is_a(vm,view,"android/view/SurfaceView")) {
    /* A video surface whose frame is already in the renderer needs no raster
     * of its own: the view's box shows that picture. */
    dvm_ref holder=ui_obj(vm,view,"holder","Landroid/view/SurfaceHolder;");
    dvm_ref surface=ui_obj(vm,holder,"surface","Landroid/view/Surface;");
    struct rt_bitmap *sb=bitmap_of(vm,ui_obj(vm,surface,"bufferBitmap","Landroid/graphics/Bitmap;"));
    if (sb && sb->surface_frame && sb->overlay_key[0] && sb->overlay_gen==sb->gen) {
      (void)(dvm_set_field)(vm,view,"drawingSeq","I",(union dvm_value) {
        .i=(int32_t)g_ui_build_seq
      });
      return sb->overlay_key;
    }
  }
  dvm_ref bitmap=ui_obj(vm,view,"drawingBitmap","Landroid/graphics/Bitmap;");
  struct rt_bitmap *bm=bitmap_of(vm,bitmap);
  /* Nothing invalidated it and it kept its size: the picture it left in the
   * last build is still its picture, whatever else made the document stale. */
  union dvm_value recorded_epoch= {0};
  (void)(dvm_get_field)(vm,view,"drawingEpoch","J",&recorded_epoch);
  const uint64_t capture_epoch=g_ui_draw_epoch;
  const bool epoch_matches=(uint64_t)recorded_epoch.j==capture_epoch;
  if (app_draw && epoch_matches && bm && bm->w==node->w && bm->h==node->h && bm->overlay_key[0] && bm->overlay_gen==bm->gen &&
      ((uint32_t)ui_int(vm,view,"drawingSeq")==g_ui_build_seq ||
       (uint32_t)ui_int(vm,view,"drawingSeq")+1==g_ui_build_seq) && !ui_int(vm,view,"drawDirty")) {
    (void)(dvm_set_field)(vm,view,"drawingSeq","I",(union dvm_value) {
      .i=(int32_t)g_ui_build_seq
    });
    ++g_ui_render_prof.reused;
    return bm->overlay_key;
  }
  if(dvm__env("LUNARIA_UI_RENDER_PROF")) {
    unsigned reason=!app_draw ? 0 : !bm ? 1 : bm->w!=node->w || bm->h!=node->h ? 2 :
                    !epoch_matches ? 3 : !bm->overlay_key[0] || bm->overlay_gen!=bm->gen ? 4 :
                    (uint32_t)ui_int(vm,view,"drawingSeq")+1!=g_ui_build_seq ? 5 : 6;
    ++g_ui_render_prof.capture_miss[reason];
  }
  /* The pixels already in the bitmap stand for everything this rebuild's
   * damage does not touch, but only if they were left by the rebuild just
   * before it — a view that sat out a rebuild (hidden, detached) missed that
   * rebuild's damage. */
  bool partial=epoch_matches && bm && bm->w==node->w && bm->h==node->h && !g_ui_frame_damage.full &&
               (uint32_t)ui_int(vm,view,"drawingSeq")+1==g_ui_build_seq && bm->overlay_key[0] && bm->overlay_gen==bm->gen;
  int32_t area[4]= {0,0,node->w,node->h};
  if (partial) {
    float ox,oy;
    if (!ui_view_to_root(vm,view,&ox,&oy)) partial=false;
    else if (!g_ui_frame_damage.any) {
      (void)(dvm_set_field)(vm,view,"drawingSeq","I",(union dvm_value) {
        .i=(int32_t)g_ui_build_seq
      });
      return bm->overlay_key;
    } else {
      area[0]=(int32_t)fmaxf(0,floorf((float)g_ui_frame_damage.l-ox));
      area[1]=(int32_t)fmaxf(0,floorf((float)g_ui_frame_damage.t-oy));
      area[2]=(int32_t)fminf((float)node->w,ceilf((float)g_ui_frame_damage.r-ox));
      area[3]=(int32_t)fminf((float)node->h,ceilf((float)g_ui_frame_damage.b-oy));
      if (area[2]<=area[0] || area[3]<=area[1]) {
        (void)(dvm_set_field)(vm,view,"drawingSeq","I",(union dvm_value) {
          .i=(int32_t)g_ui_build_seq
        });
        return bm->overlay_key;             /* the damage is elsewhere */
      }
    }
  }
  if (!bm || bm->w!=node->w || bm->h!=node->h) {
    bitmap=bitmap_new(vm,node->w,node->h);
    if (!bitmap) return NULL;
    bm=bitmap_of(vm,bitmap);
    bm->is_mutable=true;
    (void)(dvm_set_field)(vm,view,"drawingBitmap","Landroid/graphics/Bitmap;",(union dvm_value) {
      .l=bitmap
    });
    partial=false;
  }
  dvm_ref canvas=ui_obj(vm,view,"drawingCanvas","Landroid/graphics/Canvas;");
  if (!canvas) {
    canvas=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Canvas"));
    if (!canvas) return NULL;
    (void)(dvm_set_field)(vm,view,"drawingCanvas","Landroid/graphics/Canvas;",(union dvm_value) {
      .l=canvas
    });
  }
  /* Until this draw completes the bitmap is not a picture of anything. */
  (void)(dvm_set_field)(vm,view,"drawingSeq","I",(union dvm_value) {
    .i=0
  });
  (void)(dvm_set_field)(vm,view,"drawDirty","Z",(union dvm_value) {
    .i=0
  });
  uint64_t draw_started=ui_render_ns();
  union dvm_value target= {.l=bitmap},argument= {.l=canvas},ignored= {0};
  if (!canvas_set_bitmap(vm,canvas,&target,1,&ignored)) return NULL;
  /* The clear waits for the first thing that draws (canvas_bitmap): a view whose
   * only drawing is a replay of RenderNodes identical to the last capture's
   * keeps the picture it has, without a clear, a replay or an upload. */
  struct canvas_state *capture=canvas_state(vm,canvas);
  if (!capture) return NULL;
  capture->tracking=true;
  capture->defer_clear=true;
  capture->clear_partial=partial;
  memcpy(capture->clear_area,area,sizeof area);
  capture->direct_ops=capture->replays=0;
  capture->replay_depth=0;
  capture->cur_sig_ok=false;
  if (partial) {
    union dvm_value clip[4]= {{.i=area[0]},{.i=area[1]},{.i=area[2]},{.i=area[3]}};
    if (!am_vcall(vm,canvas,"clipRect","(IIII)Z",clip,4,&ignored)) return NULL;
  }
  const bool own_picture_only=ui_is_a(vm,view,"android/view/ViewGroup") && !ui_capture_draws_children(vm,view);
  capture->accelerated=true;
  const dvm_ref saved_capture = g_ui_active_capture;
  const bool saved_capture_mode=g_ui_capture_without_children;
  g_ui_active_capture=view;
  g_ui_capture_without_children=own_picture_only;
  const bool drawn=am_vcall(vm,view,"draw","(Landroid/graphics/Canvas;)V",&argument,1,&ignored);
  g_ui_capture_without_children=saved_capture_mode;
  g_ui_active_capture=saved_capture;
  capture->accelerated=false;
  capture->tracking=false;
  if (!drawn) {
    capture->last_sig_ok=false;
    canvas_settle(capture,bm);
    return NULL;
  }
  canvas_settle(capture,bm);          /* nothing drew: the picture is blank */
  /* The next capture may reuse this picture if it was one replay and nothing else. */
  capture->last_sig_ok=capture->cur_sig_ok && !capture->direct_ops && capture->replays==1;
  capture->last_sig=capture->cur_sig;
  capture->last_gen=bm->gen;
  capture->last_dst=bm;
  (void)(dvm_set_field)(vm,view,"drawingEpoch","J",(union dvm_value) {
    .j=(int64_t)capture_epoch
  });
  (void)(dvm_set_field)(vm,view,"drawingSeq","I",(union dvm_value) {
    .i=(int32_t)g_ui_build_seq
  });
  uint64_t publish_started=ui_render_ns();
  if(!bm->overlay_key[0]) bitmap_assign_key(bm);
  if(bm->overlay_gen!=bm->gen) {
    const bool sent=partial ? luna_overlay_image_argb_rect(bm->overlay_key,bm->w,bm->h,bm->px,area[0],area[1],area[2],area[3])
                    : luna_overlay_image_argb(bm->overlay_key,bm->w,bm->h,bm->px);
    if(!sent) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","Bitmap upload");
      return NULL;
    }
    bm->overlay_gen=bm->gen;
  }
  if(draw_started) {
    ++g_ui_render_prof.draws;
    g_ui_render_prof.draw_ns+=publish_started-draw_started;
    g_ui_render_prof.publish_ns+=ui_render_ns()-publish_started;
  }
  return bm->overlay_key;
}

/* createBitmap(src, x, y, w, h, matrix, filter): the w x h region, mapped
 * through the matrix into the bounding box of its image (Bitmap.createBitmap
 * does exactly this), sampled back through the inverse. */
static dvm_ref bitmap_transformed(struct dvm *vm, dvm_ref srcref, int32_t x,
                                  int32_t y, int32_t w, int32_t h,
                                  const float m[9], bool filter)
{
  float xs[4], ys[4];
  mat_map(m, 0, 0, &xs[0], &ys[0]);
  mat_map(m, (float)w, 0, &xs[1], &ys[1]);
  mat_map(m, 0, (float)h, &xs[2], &ys[2]);
  mat_map(m, (float)w, (float)h, &xs[3], &ys[3]);
  float minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
  for (int i = 1; i < 4; ++i) {
    if (xs[i] < minx) minx = xs[i];
    if (xs[i] > maxx) maxx = xs[i];
    if (ys[i] < miny) miny = ys[i];
    if (ys[i] > maxy) maxy = ys[i];
  }
  const int32_t dw = (int32_t)(maxx - minx + 0.5f), dh = (int32_t)(maxy - miny + 0.5f);
  float inv[9];
  if (dw <= 0 || dh <= 0 || !mat_invert(m, inv)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException",
               "width and height must be > 0");
    return 0;
  }
  dvm_ref r = bitmap_new(vm, dw, dh);
  struct rt_bitmap *dst = bitmap_of(vm, r);
  struct rt_bitmap *src = bitmap_of(vm, srcref);
  if (!dst || !src) return r;
  for (int32_t dy = 0; dy < dh; ++dy)
    for (int32_t dx = 0; dx < dw; ++dx) {
      float sx, sy;
      mat_map(inv, (float)dx + 0.5f + minx, (float)dy + 0.5f + miny, &sx, &sy);
      sx -= 0.5f;
      sy -= 0.5f;
      uint32_t pix = 0;
      if (sx > -1.0f && sy > -1.0f && sx < (float)w && sy < (float)h) {
        int32_t x0 = (int32_t)floorf(sx), y0 = (int32_t)floorf(sy);
        if (!filter) {
          x0 = (int32_t)(sx + 0.5f);
          y0 = (int32_t)(sy + 0.5f);
          if (x0 < 0) x0 = 0;
          if (y0 < 0) y0 = 0;
          if (x0 >= w) x0 = w - 1;
          if (y0 >= h) y0 = h - 1;
          pix = src->px[(size_t)(y + y0) * src->w + (size_t)(x + x0)];
        } else {
          const float ax = sx - (float)x0, ay = sy - (float)y0;
          int32_t x1 = x0 + 1, y1 = y0 + 1;
          if (x0 < 0) x0 = 0;
          if (y0 < 0) y0 = 0;
          if (x1 >= w) x1 = w - 1;
          if (y1 >= h) y1 = h - 1;
          const uint32_t *row0 = &src->px[(size_t)(y + y0) * src->w + x];
          const uint32_t *row1 = &src->px[(size_t)(y + y1) * src->w + x];
          for (int ch = 0; ch < 32; ch += 8) {
            const float v =
              ((float)((row0[x0] >> ch) & 0xff) * (1 - ax) +
               (float)((row0[x1] >> ch) & 0xff) * ax) * (1 - ay) +
              ((float)((row1[x0] >> ch) & 0xff) * (1 - ax) +
               (float)((row1[x1] >> ch) & 0xff) * ax) * ay;
            pix |= (uint32_t)(v + 0.5f) << ch;
          }
        }
      }
      dst->px[(size_t)dy * dw + dx] = pix;
    }
  dst->density = src->density;
  return r;
}

/* createBitmap(w, h, config) / (source) / (source, x, y, w, h[, matrix,
 * filter]) / (int[] colors, w, h, config); createScaledBitmap. */
static bool bm_create(struct dvm *vm, dvm_ref self,
                      const union dvm_value *args, int nargs,
                      union dvm_value *out)
{
  (void)self;
  const char *sig = builtin_sig(vm);
  const char *name = builtin_name(vm);
  if (dvm_streq(name,"createScaledBitmap")) {
    struct rt_bitmap *src = bitmap_of(vm, ARG(0).l);
    if (!bitmap_live(vm, src)) return false;
    if (ARG(1).i == src->w && ARG(2).i == src->h) RETL(ARG(0).l);
    RETL(bitmap_scaled(vm, src, ARG(1).i, ARG(2).i, ARG(3).i != 0));
  }
  bool metrics=sig && !strncmp(sig,"(Landroid/util/DisplayMetrics;",30);
  if (metrics || (sig && !strncmp(sig, "(II", 3))) {
    int first=metrics ? 1 : 0;
    int32_t width=args[first].i,height=args[first+1].i;
    dvm_ref config=args[first+2].l;
    if(width<=0 || height<=0) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","width and height must be > 0");
      return false;
    }
    union dvm_value ordinal= {0};
    if(config) (dvm_get_field)(vm,config,"ordinal","I",&ordinal);
    if(config && ordinal.i==5) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","Cannot create mutable HARDWARE bitmap");
      return false;
    }
    bool explicit_space=strstr(sig,"Landroid/graphics/ColorSpace;")!=NULL;
    dvm_ref space=explicit_space ? args[first+4].l : color_space_named(vm,0);
    if(!space && (!config || ordinal.i!=0)) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","Cannot create bitmap without a color space");
      return false;
    }
    if(!config) {
      dvm__throw(vm,"java/lang/NullPointerException","config");
      return false;
    }
    if(space && (!dvm__class_assignable(vm,dvm_object_class(vm,space),dvm_find_class(vm,"android/graphics/ColorSpace$Rgb")))) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","Color space must be RGB");
      return false;
    }
    if(ordinal.i<0 || ordinal.i>4) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","Unknown Bitmap config");
      return false;
    }
    bool alpha=nargs>first+3 ? args[first+3].i!=0 : true;
    dvm_ref b = bitmap_new(vm,width,height);
    struct rt_bitmap *bm = bitmap_of(vm, b);
    if (!bm) return false;
    bm->is_mutable = true;
    bm->config_index=ordinal.i==2 ? 3 : ordinal.i; /* ARGB_4444 is upgraded by Android. */
    bm->has_alpha=ordinal.i==1 ? false : alpha;
    bm->color_space=ordinal.i==0 ? 0 : ordinal.i==4 && space && color_space_id(vm,space)==0 ? color_space_named(vm,2) :
                    ordinal.i==4 && space && color_space_id(vm,space)==1 ? color_space_named(vm,3) : space;
    if(metrics && args[0].l) bm->density=rt_get_int(vm,args[0].l,"densityDpi");
    if(!bm->has_alpha) for(size_t i=0; i<(size_t)width*height; ++i) bm->px[i]=0xff000000u;
    RETL(b);
  }
  if (sig && !strncmp(sig, "([I", 3)) {           /* (colors[, off, stride], w, h, cfg) */
    struct dvm_object *a = ARG(0).l ? dvm__obj(vm, ARG(0).l) : NULL;
    const bool strided = nargs >= 6;
    const int32_t off = strided ? ARG(1).i : 0;
    const int32_t stride = strided ? ARG(2).i : ARG(1).i;
    const int32_t w = strided ? ARG(3).i : ARG(1).i;
    const int32_t h = strided ? ARG(4).i : ARG(2).i;
    if (!a) {
      dvm__throw(vm, "java/lang/NullPointerException", "colors");
      return false;
    }
    dvm_ref b = bitmap_new(vm, w, h);
    struct rt_bitmap *bm = bitmap_of(vm, b);
    if (!bm) return false;
    a = dvm__obj(vm, ARG(0).l);
    for (int32_t r = 0; r < h; ++r)
      for (int32_t c = 0; c < w; ++c) {
        const int64_t i = (int64_t)off + (int64_t)r * stride + c;
        if (i < 0 || i >= (int64_t)a->length) {
          dvm__throw(vm, "java/lang/ArrayIndexOutOfBoundsException", "colors");
          return false;
        }
        bm->px[(size_t)r * w + c] = ((uint32_t *)a->data)[i];
      }
    RETL(b);
  }
  struct rt_bitmap *src = bitmap_of(vm, ARG(0).l);
  if (!bitmap_live(vm, src)) return false;
  int32_t x = 0, y = 0, w = src->w, h = src->h;
  if (nargs >= 5) {
    x = ARG(1).i;
    y = ARG(2).i;
    w = ARG(3).i;
    h = ARG(4).i;
  }
  if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > src->w || y + h > src->h) {
    dvm__throw(vm, "java/lang/IllegalArgumentException",
               "x + width must be <= bitmap.width()");
    return false;
  }
  if (nargs >= 6 && ARG(5).l) {
    const float *mv = matrix_values(vm, ARG(5).l);
    static const float id[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    if (mv && memcmp(mv, id, sizeof id)) {
      float mcopy[9];
      memcpy(mcopy, mv, sizeof mcopy);
      dvm_pin(vm, ARG(0).l);
      dvm_ref r = bitmap_transformed(vm, ARG(0).l, x, y, w, h, mcopy,
                                     nargs >= 7 && ARG(6).i);
      dvm_unpin(vm, ARG(0).l);
      struct rt_bitmap *rb = bitmap_of(vm, r);
      src = bitmap_of(vm, ARG(0).l);
      if (rb && src) rb->has_alpha = true;
      if (!r) return false;
      RETL(r);
    }
  }
  dvm_ref b = bitmap_new(vm, w, h);
  struct rt_bitmap *bm = bitmap_of(vm, b);
  src = bitmap_of(vm, ARG(0).l);
  if (!bm) return false;
  for (int32_t r = 0; r < h; ++r)
    memcpy(&bm->px[(size_t)r * w], &src->px[(size_t)(y + r) * src->w + x],
           (size_t)w * 4);
  bm->density = src->density;
  bm->has_alpha = src->has_alpha;
  bm->config_index=src->config_index;
  bm->color_space=src->color_space;
  RETL(b);
}

static bool bm_copy(struct dvm *vm, dvm_ref self,
                    const union dvm_value *args, int nargs,
                    union dvm_value *out)
{
  (void)nargs;
  struct rt_bitmap *src = bitmap_of(vm, self);
  if (!bitmap_live(vm, src)) return false;
  dvm_ref b = bitmap_new(vm, src->w, src->h);
  struct rt_bitmap *bm = bitmap_of(vm, b);
  src = bitmap_of(vm, self);
  if (!bm) return false;
  memcpy(bm->px, src->px, (size_t)src->w * src->h * 4);
  bm->density = src->density;
  bm->has_alpha = src->has_alpha;
  bm->config_index=src->config_index;
  bm->color_space=src->color_space;
  bm->is_mutable = ARG(1).i != 0;
  RETL(b);
}

int stbi_write_jpg_to_func(void (*function)(void *, void *, int), void *context,
                           int width, int height, int components, const void *data, int quality);
struct bitmap_encoded {
  unsigned char *data;
  size_t size, capacity;
  bool failed;
};
static void bitmap_encode_write(void *context, void *data, int length)
{
  struct bitmap_encoded *buffer = context;
  if (buffer->failed || length <= 0) return;
  if ((size_t)length > (size_t)INT32_MAX - buffer->size) {
    buffer->failed = true;
    return;
  }
  size_t need = buffer->size + (size_t)length;
  if (need > buffer->capacity) {
    size_t capacity = buffer->capacity ? buffer->capacity : 4096;
    while (capacity < need) capacity = capacity > (size_t)INT32_MAX/2 ? need : capacity*2;
    void *grown = realloc(buffer->data, capacity);
    if (!grown) {
      buffer->failed = true;
      return;
    }
    buffer->data = grown;
    buffer->capacity = capacity;
  }
  memcpy(buffer->data + buffer->size, data, (size_t)length);
  buffer->size = need;
}

/* Bitmap.compress writes the chosen image format to the supplied stream. */
static bool bm_compress(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)nargs;
  struct rt_bitmap *bm = bitmap_of(vm, self);
  if (!bitmap_live(vm, bm)) return false;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "format");
    return false;
  }
  if (ARG(1).i < 0 || ARG(1).i > 100) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "quality must be 0..100");
    return false;
  }
  union dvm_value fname = { 0 };
  if (ARG(0).l) (void)(dvm_get_field)(vm, ARG(0).l, "name", "Ljava/lang/String;", &fname);
  const char *fmt = fname.l ? dvm_string_utf8(vm, fname.l) : "PNG";
  if (!ARG(2).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "stream");
    return false;
  }
  if (strcmp(fmt, "PNG") && strcmp(fmt, "JPEG")) {
    fprintf(stderr, "[bitmap] compress(%s): no encoder for this format\n", fmt);
    RETI(0);
  }
  uint8_t *rgba = malloc((size_t)bm->w * bm->h * 4);
  if (!rgba) RETI(0);
  for (size_t i = 0; i < (size_t)bm->w * bm->h; ++i) {
    const uint32_t p = bm->px[i];
    rgba[i * 4 + 0] = (uint8_t)(p >> 16);
    rgba[i * 4 + 1] = (uint8_t)(p >> 8);
    rgba[i * 4 + 2] = (uint8_t)p;
    rgba[i * 4 + 3] = (uint8_t)(p >> 24);
  }
  int len = 0;
  uint8_t *png;
  if (!strcmp(fmt, "JPEG")) {
    struct bitmap_encoded encoded = {0};
    int encoded_ok = stbi_write_jpg_to_func(bitmap_encode_write, &encoded,
                                            bm->w, bm->h, 4, rgba, ARG(1).i ? ARG(1).i : 1);
    if (!encoded_ok || encoded.failed) {
      free(encoded.data);
      free(rgba);
      RETI(0);
    }
    png = encoded.data;
    len = (int)encoded.size;
  } else png = stbi_write_png_to_mem(rgba, bm->w * 4, bm->w, bm->h, 4, &len);
  free(rgba);
  if (!png || len <= 0) {
    free(png);
    RETI(0);
  }
  dvm_ref arr = dvm_new_array(vm, 'B', "B", (uint32_t)len);
  if (arr) memcpy(dvm_array_data(vm, arr), png, (size_t)len);
  free(png);
  struct dvm_class *sc = dvm_object_class(vm, ARG(2).l);
  struct dvm_method *wr = sc ? dvm_find_method(vm, sc, "write", "([B)V") : NULL;
  if (!arr || !wr) RETI(0);
  union dvm_value a[1] = { { .l = arr } }, ign;
  if (!dvm_call(vm, wr, ARG(2).l, a, 1, &ign)) return false;
  RETI(1);
}

static bool bm_ninepatch_chunk(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value chunk={0};
  (void)(dvm_get_field)(vm,self,"ninePatchChunk","[B",&chunk);
  RETL(chunk.l);
}
static const struct rt_field rt_bitmap_fields[] = {
  {"ninePatchChunk","[B"},{"recordedSource","Landroid/graphics/Bitmap;"}, F_END
};
static const struct rt_method rt_bitmap[] = {
  M("getNinePatchChunk","()[B",bm_ninepatch_chunk),
  M("copyPixelsToBuffer", "(Ljava/nio/Buffer;)V", bm_copyPixelsToBuffer),
  M("getWidth", "()I", bm_getWidth),
  M("getHeight", "()I", bm_getHeight),
  M("getByteCount", "()I", bm_getByteCount),
  M("getAllocationByteCount", "()I", bm_getByteCount),
  M("getRowBytes", "()I", bm_getByteCount),
  M("getPixel", "(II)I", bm_getPixel),
  M("setPixel", "(III)V", bm_setPixel),
  M("getPixels", "([IIIIIII)V", bm_pixels),
  M("setPixels", "([IIIIIII)V", bm_pixels),
  M("eraseColor", "(I)V", bm_eraseColor),
  M("recycle", "()V", bm_recycle),
  M("isRecycled", "()Z", bm_flag),
  M("isMutable", "()Z", bm_flag),
  M("hasAlpha", "()Z", bm_flag),
  M("getDensity", "()I", bm_flag),
  M("setDensity", "(I)V", bm_setDensity),
  M("setHasAlpha", "(Z)V", bm_setHasAlpha),
  M("setPremultiplied", "(Z)V", bm_setPremultiplied),
  M("isPremultiplied", "()Z", bm_isPremultiplied),
  M("reconfigure", "(IILandroid/graphics/Bitmap$Config;)V", bm_reconfigure),
  /* A hint that the bitmap is about to be drawn, so a device can upload it
   * ahead of time; the raster here is already where drawing reads it. */
  M("prepareToDraw", "()V", empty_void),
  M("getConfig", "()Landroid/graphics/Bitmap$Config;", bm_getConfig),
  M("getColorSpace", "()Landroid/graphics/ColorSpace;", bm_getColorSpace),
  M("copy", "(Landroid/graphics/Bitmap$Config;Z)Landroid/graphics/Bitmap;", bm_copy),
  M("compress",
  "(Landroid/graphics/Bitmap$CompressFormat;ILjava/io/OutputStream;)Z",
  bm_compress),
  SM("createBitmap", "(IILandroid/graphics/Bitmap$Config;Z)Landroid/graphics/Bitmap;", bm_create),
  SM("createBitmap", "(IILandroid/graphics/Bitmap$Config;ZLandroid/graphics/ColorSpace;)Landroid/graphics/Bitmap;", bm_create),
  SM("createBitmap", "(Landroid/util/DisplayMetrics;IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;", bm_create),
  SM("createBitmap", "(Landroid/util/DisplayMetrics;IILandroid/graphics/Bitmap$Config;Z)Landroid/graphics/Bitmap;", bm_create),
  SM("createBitmap", "(Landroid/util/DisplayMetrics;IILandroid/graphics/Bitmap$Config;ZLandroid/graphics/ColorSpace;)Landroid/graphics/Bitmap;", bm_create),
  SM("createBitmap", "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;",
  bm_create),
  SM("createBitmap", "(Landroid/graphics/Bitmap;)Landroid/graphics/Bitmap;",
  bm_create),
  SM("createBitmap", "(Landroid/graphics/Bitmap;IIII)Landroid/graphics/Bitmap;",
  bm_create),
  SM("createBitmap",
  "(Landroid/graphics/Bitmap;IIIILandroid/graphics/Matrix;Z)Landroid/graphics/Bitmap;",
  bm_create),
  SM("createBitmap", "([IIILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;",
  bm_create),
  SM("createBitmap",
  "([IIIIILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;",
  bm_create),
  SM("createScaledBitmap", "(Landroid/graphics/Bitmap;IIZ)Landroid/graphics/Bitmap;",
  bm_create),
  M_END,
};

static const struct rt_field rt_path_op_sfields[]={
  {"DIFFERENCE","Landroid/graphics/Path$Op;"},{"INTERSECT","Landroid/graphics/Path$Op;"},
  {"UNION","Landroid/graphics/Path$Op;"},{"XOR","Landroid/graphics/Path$Op;"},
  {"REVERSE_DIFFERENCE","Landroid/graphics/Path$Op;"},F_END
};
static const struct rt_field rt_path_fill_sfields[]= {
  {"WINDING","Landroid/graphics/Path$FillType;"},{"EVEN_ODD","Landroid/graphics/Path$FillType;"},
  {"INVERSE_WINDING","Landroid/graphics/Path$FillType;"},{"INVERSE_EVEN_ODD","Landroid/graphics/Path$FillType;"},F_END
};
static const struct rt_field rt_region_op_fields[]= {{"nativeInt","I"},F_END};
static const struct rt_field rt_region_op_sfields[]= {
  {"DIFFERENCE","Landroid/graphics/Region$Op;"},{"INTERSECT","Landroid/graphics/Region$Op;"},
  {"UNION","Landroid/graphics/Region$Op;"},{"XOR","Landroid/graphics/Region$Op;"},
  {"REVERSE_DIFFERENCE","Landroid/graphics/Region$Op;"},{"REPLACE","Landroid/graphics/Region$Op;"},F_END
};
static const struct rt_field rt_path_direction_sfields[]= {
  {"CW","Landroid/graphics/Path$Direction;"},{"CCW","Landroid/graphics/Path$Direction;"},F_END
};
static const struct rt_field rt_scale_type_sfields[] = {
  { "MATRIX", "Landroid/widget/ImageView$ScaleType;" },
  { "FIT_XY", "Landroid/widget/ImageView$ScaleType;" },
  { "FIT_START", "Landroid/widget/ImageView$ScaleType;" },
  { "FIT_CENTER", "Landroid/widget/ImageView$ScaleType;" },
  { "FIT_END", "Landroid/widget/ImageView$ScaleType;" },
  { "CENTER", "Landroid/widget/ImageView$ScaleType;" },
  { "CENTER_CROP", "Landroid/widget/ImageView$ScaleType;" },
  { "CENTER_INSIDE", "Landroid/widget/ImageView$ScaleType;" },
  F_END
};

/* KeyCharacterMap.deviceHasKey(keyCode): the handset's physical keys are
 * power and the volume rocker (KEYCODE_VOLUME_UP 24, _DOWN 25, POWER 26);
 * back/home/menu are on-screen gestures, not keys. */
static bool kcm_deviceHasKey(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)nargs;
  const int32_t k = ARG(0).i;
  RETI(k == 24 || k == 25 || k == 26);
}

static bool kcm_deviceHasKeys(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)self;
  (void)nargs;
  struct dvm_object *a = ARG(0).l ? dvm__obj(vm, ARG(0).l) : NULL;
  const uint32_t n = a ? a->length : 0;
  dvm_ref r = dvm_new_array(vm, 'Z', "Z", n);
  a = ARG(0).l ? dvm__obj(vm, ARG(0).l) : NULL;
  uint8_t *d = r ? dvm_array_data(vm, r) : NULL;
  for (uint32_t i = 0; d && a && i < n; ++i) {
    const int32_t k = ((int32_t *)a->data)[i];
    d[i] = k == 24 || k == 25 || k == 26;
  }
  RETL(r);
}

static const struct rt_method rt_key_character_map[] = {
  SM("deviceHasKey", "(I)Z", kcm_deviceHasKey),
  SM("deviceHasKeys", "([I)[Z", kcm_deviceHasKeys),
  M_END,
};

static const struct rt_field rt_bitmap_config_sfields[] = {
  { "ALPHA_8", "Landroid/graphics/Bitmap$Config;" },
  { "RGB_565", "Landroid/graphics/Bitmap$Config;" },
  { "ARGB_4444", "Landroid/graphics/Bitmap$Config;" },
  { "ARGB_8888", "Landroid/graphics/Bitmap$Config;" },
  { "RGBA_F16", "Landroid/graphics/Bitmap$Config;" },
  { "HARDWARE", "Landroid/graphics/Bitmap$Config;" },
  { "RGBA_1010102", "Landroid/graphics/Bitmap$Config;" },
  F_END
};

static const struct rt_field rt_bitmap_format_sfields[] = {
  { "JPEG", "Landroid/graphics/Bitmap$CompressFormat;" },
  { "PNG", "Landroid/graphics/Bitmap$CompressFormat;" },
  { "WEBP", "Landroid/graphics/Bitmap$CompressFormat;" },
  { "WEBP_LOSSY", "Landroid/graphics/Bitmap$CompressFormat;" },
  { "WEBP_LOSSLESS", "Landroid/graphics/Bitmap$CompressFormat;" },
  F_END
};

/* Private C BitmapDrawable placement and software Canvas bridge. */
static bool bd_get_paint(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                         int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  dvm_ref paint=ui_obj(vm,self,"paint","Landroid/graphics/Paint;");
  if (!paint) {
    paint=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Paint"));
    if (!paint) return false;
    (void)(dvm_set_field)(vm,self,"paint","Landroid/graphics/Paint;",(union dvm_value) {
      .l=paint
    });
    union dvm_value flags= {.i=6},ignored= {0};
    if (!paint_init(vm,paint,&flags,1,&ignored)) return false;
  }
  RETL(paint);
}
static int32_t bd_scaled_dimension(int32_t size,int32_t source,int32_t target)
{
  if (!source || !target || source==target) return size;
  uint32_t bits=(uint32_t)size*(uint32_t)target+(uint32_t)(source/2-(source<0 && source%2));
  int32_t rounded;
  memcpy(&rounded,&bits,sizeof rounded);
  return rounded==INT32_MIN && source==-1 ? INT32_MIN : rounded/source;
}
static void bd_compute_size(struct dvm *vm,dvm_ref self)
{
  struct rt_bitmap *bm=bitmap_of(vm,ui_obj(vm,self,"bitmap","Landroid/graphics/Bitmap;"));
  int32_t target=ui_int(vm,self,"targetDensity");
  union dvm_value width= {.i=bm ? bd_scaled_dimension(bm->w,bm->density,target) : -1};
  union dvm_value height= {.i=bm ? bd_scaled_dimension(bm->h,bm->density,target) : -1};
  (void)(dvm_set_field)(vm,self,"bitmapWidth","I",width);
  (void)(dvm_set_field)(vm,self,"bitmapHeight","I",height);
}
static bool bd_init(struct dvm *vm, dvm_ref self,
                    const union dvm_value *args, int nargs,
                    union dvm_value *out)
{
  union dvm_value ignored = {0};
  if (!drawable_init(vm, self, NULL, 0, &ignored)) return false;
  bool resource_ctor=strstr(builtin_sig(vm),"Landroid/content/res/Resources;")!=NULL;
  union dvm_value b= {.l=nargs>=2 ? ARG(1).l : nargs && !resource_ctor ? ARG(0).l : 0};
  (void)(dvm_set_field)(vm,self,"bitmap","Landroid/graphics/Bitmap;",b);
  (void)(dvm_set_field)(vm,self,"gravity","I",(union dvm_value) {
    .i=0x77
  });
  int32_t density=160;
  if (resource_ctor && ARG(0).l) {
    union dvm_value metrics= {0};
    if (!am_vcall(vm,ARG(0).l,"getDisplayMetrics","()Landroid/util/DisplayMetrics;",NULL,0,&metrics)) return false;
    density=ui_int(vm,metrics.l,"densityDpi");
    if (!density) density=160;
  }
  (void)(dvm_set_field)(vm,self,"targetDensity","I",(union dvm_value) {
    .i=density
  });
  (void)(dvm_set_field)(vm,self,"tileModeX","I",(union dvm_value) {
    .i=-1
  });
  (void)(dvm_set_field)(vm,self,"tileModeY","I",(union dvm_value) {
    .i=-1
  });
  bd_compute_size(vm,self);
  union dvm_value paint= {0};
  if (!bd_get_paint(vm,self,NULL,0,&paint)) return false;
  RETV();
}

static bool bd_getBitmap(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value b = { 0 };
  (void)(dvm_get_field)(vm, self, "bitmap", "Landroid/graphics/Bitmap;", &b);
  RETL(b.l);
}

/* The intrinsic size is the bitmap's, scaled from its density to the
 * display's, as BitmapDrawable computes it. */
static bool bd_intrinsic(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI(ui_int(vm,self,strstr(builtin_name(vm),"Width") ? "bitmapWidth" : "bitmapHeight"));
}
static bool bd_color_filter(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value paint= {0},filter= {0};
  if(!bd_get_paint(vm,self,NULL,0,&paint))return false;
  if(builtin_name(vm)[0]=='s') {
    filter=nargs ? ARG(0) : filter;
    union dvm_value previous = {0};
    (dvm_get_field)(vm,paint.l,"colorFilter","Landroid/graphics/ColorFilter;",&previous);
    if(previous.l==filter.l) RETV();
    (dvm_set_field)(vm,paint.l,"colorFilter","Landroid/graphics/ColorFilter;",filter);
    (dvm_set_field)(vm,self,"colorFilter","Landroid/graphics/ColorFilter;",filter);
    return am_vcall(vm,self,"invalidateSelf","()V",NULL,0,out);
  }
  (dvm_get_field)(vm,paint.l,"colorFilter","Landroid/graphics/ColorFilter;",&filter);
  RETL(filter.l);
}
static bool bd_property(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                        int nargs,union dvm_value *out)
{
  (void)nargs;
  const char *name=builtin_name(vm);
  if (dvm_streq(name,"setBitmap")) {
    if (ui_obj(vm,self,"bitmap","Landroid/graphics/Bitmap;")!=ARG(0).l) {
      (void)(dvm_set_field)(vm,self,"bitmap","Landroid/graphics/Bitmap;",ARG(0));
      bd_compute_size(vm,self);
      ui_invalidate();
    }
    RETV();
  }
  if (dvm_streq(name,"setTargetDensity")) {
    int32_t density=ARG(0).i;
    if (strstr(builtin_sig(vm),"DisplayMetrics")) {
      if (!ARG(0).l) {
        dvm__throw(vm,"java/lang/NullPointerException","metrics");
        return false;
      }
      density=ui_int(vm,ARG(0).l,"densityDpi");
    } else if (strstr(builtin_sig(vm),"Canvas")) {
      union dvm_value result= {0};
      if (!am_vcall(vm,ARG(0).l,"getDensity","()I",NULL,0,&result)) return false;
      density=result.i;
    }
    if (!density) density=160;
    if (density!=ui_int(vm,self,"targetDensity")) {
      (void)(dvm_set_field)(vm,self,"targetDensity","I",(union dvm_value) {
        .i=density
      });
      bd_compute_size(vm,self);
      ui_invalidate();
    }
    RETV();
  }
  if (strstr(name,"Gravity") || strstr(name,"Mirrored")) {
    bool gravity=strstr(name,"Gravity")!=NULL;
    const char *field=gravity ? "gravity" : "autoMirrored", *type=gravity ? "I" : "Z";
    union dvm_value old= {0};
    (void)(dvm_get_field)(vm,self,field,type,&old);
    if (name[0]!='s') RETI(old.i);
    if (old.i!=ARG(0).i) {
      (void)(dvm_set_field)(vm,self,field,type,ARG(0));
      ui_invalidate();
    }
    RETV();
  }
  union dvm_value paint= {0},value= {0};
  if (!bd_get_paint(vm,self,NULL,0,&paint)) return false;
  if (strstr(name,"Alpha")) {
    (void)(dvm_get_field)(vm,paint.l,"color","I",&value);
    if (name[0]!='s') RETI(value.u>>24);
    const uint32_t alpha=ARG(0).u&255u;
    if ((value.u>>24)==alpha) RETV();
    value.u=(value.u&0x00ffffffu) | (alpha<<24);
    (void)(dvm_set_field)(vm,paint.l,"color","I",value);
    return am_vcall(vm,self,"invalidateSelf","()V",NULL,0,out);
  } else {
    int bit=strstr(name,"AntiAlias") ? 1 : strstr(name,"FilterBitmap") ? 2 : 4;
    (void)(dvm_get_field)(vm,paint.l,"flags","I",&value);
    if (name[0]!='s') RETI((value.i&bit)!=0);
    value.i=ARG(0).i ? value.i|bit : value.i&~bit;
    (void)(dvm_set_field)(vm,paint.l,"flags","I",value);
  }
  ui_invalidate();
  RETV();
}
static bool bd_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                    int nargs,union dvm_value *out)
{
  (void)nargs;
  dvm_ref bitmap=ui_obj(vm,self,"bitmap","Landroid/graphics/Bitmap;");
  if (!bitmap) RETV();
  if (!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","canvas");
    return false;
  }
  struct rt_bitmap *bm=bitmap_of(vm,bitmap);
  if (!bitmap_live(vm,bm)) return false;
  if (ui_int(vm,self,"tileModeX")!=-1 || ui_int(vm,self,"tileModeY")!=-1) {
    dvm__throw(vm,"java/lang/UnsupportedOperationException","BitmapDrawable tiles are not implemented");
    return false;
  }
  union dvm_value bounds= {0},paint= {0},iw= {0},ih= {0},ignored= {0};
  if (!drawable_get_bounds(vm,self,NULL,0,&bounds) || !bd_get_paint(vm,self,NULL,0,&paint)) return false;
  iw.i=ui_int(vm,self,"bitmapWidth");
  ih.i=ui_int(vm,self,"bitmapHeight");
  dvm_ref rect=ui_obj(vm,self,"drawRect","Landroid/graphics/Rect;");
  if (!rect) {
    rect=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Rect"));
    if (!rect) return false;
    (void)(dvm_set_field)(vm,self,"drawRect","Landroid/graphics/Rect;",(union dvm_value) {
      .l=rect
    });
  }
  union dvm_value place[]= {{.i=ui_int(vm,self,"gravity")},iw,ih,bounds,{.l=rect},
    {.i=ui_int(vm,self,"layoutDirection")}
  };
  if (!gravity_apply(vm,0,place,6,&ignored)) return false;
  int32_t left=ui_int(vm,rect,"left"),top=ui_int(vm,rect,"top");
  int32_t right=ui_int(vm,rect,"right"),bottom=ui_int(vm,rect,"bottom");
  if (right<=left || bottom<=top || bm->w<=0 || bm->h<=0) RETV();
  dvm_ref matrix=ui_obj(vm,self,"drawMatrix","Landroid/graphics/Matrix;");
  if (!matrix) {
    matrix=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Matrix"));
    if (!matrix) return false;
    (void)(dvm_set_field)(vm,self,"drawMatrix","Landroid/graphics/Matrix;",(union dvm_value) {
      .l=matrix
    });
  }
  float *values=matrix_values(vm,matrix);
  if (!values) return false;
  bool mirror=ui_int(vm,self,"autoMirrored") && ui_int(vm,self,"layoutDirection")==1;
  float width=(float)((int64_t)right-left),height=(float)((int64_t)bottom-top);
  memset(values,0,9*sizeof *values);
  values[0]=(mirror ? -width : width)/bm->w;
  values[4]=height/bm->h;
  values[2]=(float)(mirror ? right : left);
  values[5]=(float)top;
  values[8]=1;
  union dvm_value draw[]= {{.l=bitmap},{.l=matrix},paint};
  return am_vcall(vm,ARG(0).l,"drawBitmap","(Landroid/graphics/Bitmap;Landroid/graphics/Matrix;Landroid/graphics/Paint;)V",draw,3,out);
}
static const struct rt_field rt_bitmap_drawable_fields[] = {
  {"bitmap","Landroid/graphics/Bitmap;"}, {"paint","Landroid/graphics/Paint;"},
  {"drawMatrix","Landroid/graphics/Matrix;"}, {"drawRect","Landroid/graphics/Rect;"},
  {"targetDensity","I"},{"bitmapWidth","I"},{"bitmapHeight","I"},
  {"gravity","I"},{"autoMirrored","Z"},
  {"tileModeX","I"},{"tileModeY","I"},F_END
};


/* ---- android.graphics.NinePatch / NinePatchDrawable --------------------
 *
 * A bitmap with a chunk that says which columns and rows stretch.  The chunk
 * is the serialised Res_png_9patch an app (or aapt) hands to the constructor:
 * wasDeserialized, numXDivs, numYDivs, numColors as bytes, two skipped
 * words, the four paddings, a skipped word — 32 bytes — then the x divs,
 * the y divs and the colours, all native-endian int32.  Divs come in pairs,
 * [start, end) of a stretchable run. */
static dvm_ref np_obj(struct dvm *vm, dvm_ref o, const char *name,
                      const char *type)
{
  union dvm_value v = { 0 };
  if (o) (void)(dvm_get_field)(vm, o, name, type, &v);
  return v.l;
}

struct ninepatch_chunk {
  int32_t nx, ny;
  const int32_t *x, *y;
  int32_t pad[4];                  /* left, right, top, bottom */
};

static bool ninepatch_parse(struct dvm *vm, dvm_ref chunk,
                            struct ninepatch_chunk *c)
{
  struct dvm_object *a = chunk ? dvm__obj(vm, chunk) : NULL;
  if (!a || a->length < 32) return false;
  const uint8_t *b = a->data;
  c->nx = b[1];
  c->ny = b[2];
  if (32u + 4u * (uint32_t)(c->nx + c->ny) > a->length) return false;
  memcpy(c->pad, b + 12, sizeof c->pad);
  c->x = (const int32_t *)(b + 32);
  c->y = c->x + c->nx;
  return true;
}

static bool np_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  (void)out;
  union dvm_value v = { .l = nargs > 0 ? ARG(0).l : 0 };
  (void)(dvm_set_field)(vm, self, "bitmap", "Landroid/graphics/Bitmap;", v);
  v.l = nargs > 1 ? ARG(1).l : 0;
  (void)(dvm_set_field)(vm, self, "chunk", "[B", v);
  v.l = nargs > 2 ? ARG(2).l : 0;
  (void)(dvm_set_field)(vm, self, "name", "Ljava/lang/String;", v);
  RETV();
}

static bool np_get_bitmap(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(np_obj(vm, self, "bitmap", "Landroid/graphics/Bitmap;"));
}

static bool np_get_width(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_bitmap *bm = bitmap_of(vm, np_obj(vm, self, "bitmap",
                                   "Landroid/graphics/Bitmap;"));
  RETI(bm ? bm->w : 0);
}

static bool np_get_height(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_bitmap *bm = bitmap_of(vm, np_obj(vm, self, "bitmap",
                                   "Landroid/graphics/Bitmap;"));
  RETI(bm ? bm->h : 0);
}

static bool np_is_chunk(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  struct ninepatch_chunk c;
  RETI(ninepatch_parse(vm, ARG(0).l, &c) ? 1 : 0);
}

static const struct rt_field rt_ninepatch_fields[] = {
  { "bitmap", "Landroid/graphics/Bitmap;" }, { "chunk", "[B" },
  { "name", "Ljava/lang/String;" }, F_END
};

static const struct rt_method rt_ninepatch[] = {
  M("<init>", "(Landroid/graphics/Bitmap;[B)V", np_init),
  M("<init>", "(Landroid/graphics/Bitmap;[BLjava/lang/String;)V", np_init),
  M("getBitmap", "()Landroid/graphics/Bitmap;", np_get_bitmap),
  M("getWidth", "()I", np_get_width),
  M("getHeight", "()I", np_get_height),
  SM("isNinePatchChunk", "([B)Z", np_is_chunk),
  M_END,
};

static dvm_ref npd_patch(struct dvm *vm, dvm_ref self)
{
  return np_obj(vm, self, "ninePatch", "Landroid/graphics/NinePatch;");
}

/* NinePatchDrawable(Resources, NinePatch) / (NinePatch), and the form that
 * builds its NinePatch from a bitmap and a chunk. */
static bool npd_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  union dvm_value initialized={0};
  if(!drawable_init(vm,self,NULL,0,&initialized)) return false;
  union dvm_value np = { 0 };
  if (nargs >= 3) {
    struct dvm_class *c = dvm__class_by_desc(vm, "Landroid/graphics/NinePatch;");
    np.l = c ? dvm_new_object(vm, c) : 0;
    if (np.l) {
      union dvm_value a[3] = { ARG(1), ARG(2), { .l = nargs > 4 ? ARG(4).l : 0 } };
      union dvm_value ignored = { 0 };
      (void)np_init(vm, np.l, a, 3, &ignored);
    }
  } else {
    np.l = nargs > 1 ? ARG(1).l : nargs > 0 ? ARG(0).l : 0;
    /* (Resources, NinePatch) and (NinePatch): take whichever is one. */
    struct dvm_class *want = dvm__class_by_desc(vm, "Landroid/graphics/NinePatch;");
    struct dvm_class *got = np.l ? dvm_object_class(vm, np.l) : NULL;
    if (nargs > 1 && !(got && want && dvm__class_assignable(vm, got, want)))
      np.l = 0;
  }
  (void)(dvm_set_field)(vm, self, "ninePatch", "Landroid/graphics/NinePatch;", np);
  RETV();
}

static bool npd_intrinsic_w(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  return np_get_width(vm, npd_patch(vm, self), args, nargs, out);
}

static bool npd_intrinsic_h(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  return np_get_height(vm, npd_patch(vm, self), args, nargs, out);
}

/* getPadding(Rect): the chunk's content insets; true when there are any. */
static bool npd_get_padding(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)nargs;
  struct ninepatch_chunk c;
  dvm_ref np = npd_patch(vm, self);
  const bool have = np && ninepatch_parse(vm, np_obj(vm, np, "chunk", "[B"), &c);
  dvm_ref r = ARG(0).l;
  if (r) {
    rt_set_int(vm, r, "left", have ? c.pad[0] : 0);
    rt_set_int(vm, r, "right", have ? c.pad[1] : 0);
    rt_set_int(vm, r, "top", have ? c.pad[2] : 0);
    rt_set_int(vm, r, "bottom", have ? c.pad[3] : 0);
  }
  RETI(have && (c.pad[0] | c.pad[1] | c.pad[2] | c.pad[3]) ? 1 : 0);
}

/* Map each fixed/stretch run independently, including multiple stretch runs.
 * If fixed runs alone exceed the destination, collapse stretch runs and
 * proportionally shrink the fixed runs. */
static bool np_axis(const int32_t *divs,int n,int size,float start,float length,
                    int source[258],float dest[258])
{
  if(n<2 || (n&1) || n>254 || size<=0) return false;
  source[0]=0;
  int stretch=0;
  for(int i=0;i<n;++i) {
    int v;
    memcpy(&v,divs+i,sizeof v);
    if(v<source[i] || v>size) return false;
    source[i+1]=v;
    if(i&1) stretch+=v-source[i];
  }
  source[n+1]=size;
  int fixed=size-stretch;
  float fixed_scale=fixed>0 && length<fixed ? length/fixed : 1;
  float stretch_scale=stretch>0 ? fmaxf(0,length-fixed)/stretch : 0;
  dest[0]=start;
  for(int i=0;i<=n;++i)
    dest[i+1]=dest[i]+(source[i+1]-source[i])*((i&1)?stretch_scale:fixed_scale);
  dest[n+1]=start+length;
  return true;
}

static bool npd_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                     int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","canvas");
    return false;
  }
  dvm_ref np=npd_patch(vm,self),bitmap=np_obj(vm,np,"bitmap","Landroid/graphics/Bitmap;");
  struct rt_bitmap *bm=bitmap_of(vm,bitmap);
  if(!bm) RETV();
  if(!bitmap_live(vm,bm)) return false;
  struct ninepatch_chunk chunk;
  if(!ninepatch_parse(vm,np_obj(vm,np,"chunk","[B"),&chunk)) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","invalid nine-patch chunk");
    return false;
  }
  union dvm_value bounds={0},paint={0};
  if(!drawable_get_bounds(vm,self,NULL,0,&bounds) || !bd_get_paint(vm,self,NULL,0,&paint)) return false;
  float left=ui_int(vm,bounds.l,"left"),top=ui_int(vm,bounds.l,"top");
  float width=(float)((int64_t)ui_int(vm,bounds.l,"right")-ui_int(vm,bounds.l,"left"));
  float height=(float)((int64_t)ui_int(vm,bounds.l,"bottom")-ui_int(vm,bounds.l,"top"));
  if(width<=0 || height<=0) RETV();
  int sx[258],sy[258];
  float dx[258],dy[258];
  if(!np_axis(chunk.x,chunk.nx,bm->w,left,width,sx,dx) ||
     !np_axis(chunk.y,chunk.ny,bm->h,top,height,sy,dy)) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","invalid nine-patch divisions");
    return false;
  }
  const char *fields[]={"sourceRect","destRect"};
  const char *types[]={"Landroid/graphics/Rect;","Landroid/graphics/RectF;"};
  dvm_ref rects[2];
  for(int i=0;i<2;++i) {
    rects[i]=np_obj(vm,self,fields[i],types[i]);
    if(!rects[i]) {
      rects[i]=dvm_new_object(vm,dvm__class_by_desc(vm,types[i]));
      if(!rects[i]) return false;
      (void)(dvm_set_field)(vm,self,fields[i],types[i],(union dvm_value){.l=rects[i]});
    }
  }
  const char *edges[]={"left","top","right","bottom"};
  for(int y=0;y<=chunk.ny;++y) for(int x=0;x<=chunk.nx;++x) {
    if(sx[x]==sx[x+1] || sy[y]==sy[y+1] || dx[x]>=dx[x+1] || dy[y]>=dy[y+1]) continue;
    int src[]={sx[x],sy[y],sx[x+1],sy[y+1]};
    float dst[]={dx[x],dy[y],dx[x+1],dy[y+1]};
    for(int i=0;i<4;++i) {
      rt_set_int(vm,rects[0],edges[i],src[i]);
      (void)(dvm_set_field)(vm,rects[1],edges[i],"F",(union dvm_value){.f=dst[i]});
    }
    union dvm_value draw[]={{.l=bitmap},{.l=rects[0]},{.l=rects[1]},paint};
    if(!am_vcall(vm,ARG(0).l,"drawBitmap","(Landroid/graphics/Bitmap;Landroid/graphics/Rect;Landroid/graphics/RectF;Landroid/graphics/Paint;)V",draw,4,out)) return false;
  }
  RETV();
}

static const struct rt_field rt_ninepatch_drawable_fields[] = {
  { "ninePatch", "Landroid/graphics/NinePatch;" },
  {"paint","Landroid/graphics/Paint;"},
  {"sourceRect","Landroid/graphics/Rect;"}, {"destRect","Landroid/graphics/RectF;"}, F_END
};

static const struct rt_method rt_ninepatch_drawable[] = {
  M("setColorFilter","(Landroid/graphics/ColorFilter;)V",bd_color_filter),
  M("getColorFilter","()Landroid/graphics/ColorFilter;",bd_color_filter),
  M("setDither","(Z)V",bd_property),
  M("draw","(Landroid/graphics/Canvas;)V",npd_draw),
  M("setAlpha","(I)V",bd_property), M("getAlpha","()I",bd_property),
  M("<init>", "(Landroid/graphics/NinePatch;)V", npd_init),
  M("<init>", "(Landroid/content/res/Resources;Landroid/graphics/NinePatch;)V",
  npd_init),
  M("<init>", "(Landroid/content/res/Resources;Landroid/graphics/Bitmap;[B"
  "Landroid/graphics/Rect;Ljava/lang/String;)V", npd_init),
  M("getIntrinsicWidth", "()I", npd_intrinsic_w),
  M("getIntrinsicHeight", "()I", npd_intrinsic_h),
  M("getMinimumWidth", "()I", npd_intrinsic_w),
  M("getMinimumHeight", "()I", npd_intrinsic_h),
  M("getPadding", "(Landroid/graphics/Rect;)Z", npd_get_padding),
  M_END,
};

/* The drawable as CSS border-image: the bitmap, cut where the chunk's
 * stretchable runs begin and end, with the middle filled.  A chunk with more
 * than one run per axis is cut at its outermost edges. */
static bool ninepatch_border_image_css(struct dvm *vm, dvm_ref drawable,
                                       char *out, size_t n)
{
  dvm_ref np = npd_patch(vm, drawable);
  dvm_ref bitmap = np_obj(vm, np, "bitmap", "Landroid/graphics/Bitmap;");
  struct rt_bitmap *bm = bitmap_of(vm, bitmap);
  struct ninepatch_chunk c;
  if (!bm || !ninepatch_parse(vm, np_obj(vm, np, "chunk", "[B"), &c) ||
      c.nx < 2 || c.ny < 2)
    return false;
  const char *png = bitmap_png_path(vm, bitmap);
  if (!png) return false;
  const int32_t l = c.x[0], r = bm->w - c.x[c.nx - 1];
  const int32_t t = c.y[0], b = bm->h - c.y[c.ny - 1];
  snprintf(out, n, "border-image-source:url('%s');"
                   "border-image-slice:%d %d %d %d fill;"
                   "border-image-width:%dpx %dpx %dpx %dpx;",
           png, t, r, b, l, t, r, b, l);
  return true;
}

static const struct rt_method rt_bitmap_drawable[] = {
  M("setColorFilter","(Landroid/graphics/ColorFilter;)V",bd_color_filter),
  M("getColorFilter","()Landroid/graphics/ColorFilter;",bd_color_filter),
  M("<init>","()V",bd_init),
  M("<init>","(Landroid/content/res/Resources;)V",bd_init),
  M("draw","(Landroid/graphics/Canvas;)V",bd_draw),
  M("getPaint","()Landroid/graphics/Paint;",bd_get_paint),
  M("setBitmap","(Landroid/graphics/Bitmap;)V",bd_property),
  M("setTargetDensity","(I)V",bd_property),
  M("setTargetDensity","(Landroid/util/DisplayMetrics;)V",bd_property),
  M("setTargetDensity","(Landroid/graphics/Canvas;)V",bd_property),
  M("setGravity","(I)V",bd_property), M("getGravity","()I",bd_property),
  M("setAutoMirrored","(Z)V",bd_property), M("isAutoMirrored","()Z",bd_property),
  M("setAlpha","(I)V",bd_property), M("getAlpha","()I",bd_property),
  M("setFilterBitmap","(Z)V",bd_property), M("isFilterBitmap","()Z",bd_property),
  M("setAntiAlias","(Z)V",bd_property), M("hasAntiAlias","()Z",bd_property),
  M("setDither","(Z)V",bd_property), M("hasDither","()Z",bd_property),
  M("<init>", "(Landroid/graphics/Bitmap;)V", bd_init),
  M("<init>", "(Landroid/content/res/Resources;Landroid/graphics/Bitmap;)V",
  bd_init),
  M("getBitmap", "()Landroid/graphics/Bitmap;", bd_getBitmap),
  M("getIntrinsicWidth", "()I", bd_intrinsic),
  M("getIntrinsicHeight", "()I", bd_intrinsic),
  M_END,
};

/* ImageView.setImageBitmap(b) is setImageDrawable(new BitmapDrawable(b)). */
static bool image_set_bitmap(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  (void)nargs;
  (void)out;
  dvm_ref d = 0;
  if (ARG(0).l) {
    struct dvm_class *c =
      dvm__class_by_desc(vm, "Landroid/graphics/drawable/BitmapDrawable;");
    d = c ? dvm_new_object(vm, c) : 0;
    if (d) {
      dvm_pin(vm,d);
      union dvm_value resources= {0},ignored= {0};
      bool good=am_vcall(vm,self,"getResources","()Landroid/content/res/Resources;",NULL,0,&resources);
      union dvm_value constructor[]= {resources,ARG(0)};
      if (good) good=am_vcall(vm,d,"<init>",
                                "(Landroid/content/res/Resources;Landroid/graphics/Bitmap;)V",constructor,2,&ignored);
      dvm_unpin(vm,d);
      if (!good) return false;
    }
  }
  union dvm_value v = { .l = d };
  return image_set_drawable(vm,self,&v,1,out);
}

static bool gd_setColors(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  dvm_ref colors=0;
  if (ARG(0).l) {
    uint32_t n=dvm_array_length(vm,ARG(0).l);
    colors=dvm_new_array(vm,'I',"I",n);
    if (!colors) return false;
    if (n) memcpy(dvm_array_data(vm,colors),dvm_array_data(vm,ARG(0).l),(size_t)n*sizeof(int32_t));
  }
  (void)(dvm_set_field)(vm,self,"colors","[I",(union dvm_value) {
    .l=colors
  });
  (void)(dvm_set_field)(vm,self,"positions","[F",(union dvm_value) {
    .l=nargs>1 ? ARG(1).l : 0
  });
  ui_invalidate();
  RETV();
}

static bool gd_init(struct dvm *vm, dvm_ref self,
                    const union dvm_value *args, int nargs,
                    union dvm_value *out)
{
  if (!drawable_init(vm,self,NULL,0,out)) return false;
  rt_set_int(vm,self,"alpha",255);
  rt_set_int(vm,self,"width",-1);
  rt_set_int(vm,self,"height",-1);
  rt_set_int(vm,self,"strokeWidth",-1);
  rt_set_int(vm,self,"color",0);
  if (nargs >= 2) {         /* (Orientation, int[] colors) */
    if (!gd_setColors(vm,self,args+1,1,out)) return false;
    (void)(dvm_set_field)(vm, self, "orientation",
                        "Landroid/graphics/drawable/GradientDrawable$Orientation;",
                        ARG(0));
  }
  RETV();
}

static bool gd_set_int(struct dvm *vm, dvm_ref self,
                       const union dvm_value *args, int nargs,
                       union dvm_value *out)
{
  (void)nargs;
  (void)out;
  const char *n = builtin_name(vm);
  const char *field = dvm_streq(n,"setShape") ? "shape"
                      : dvm_streq(n,"setGradientType") ? "gradientType"
                      : dvm_streq(n,"setAlpha") ? "alpha" : NULL;
  if (field) rt_set_int(vm, self, field, ARG(0).i);
  ui_invalidate();
  RETV();
}

static bool gd_setCornerRadius(struct dvm *vm, dvm_ref self,
                               const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  (void)nargs;
  (void)out;
  union dvm_value v = { .f = fmaxf(0,ARG(0).f) };
  (void)(dvm_set_field)(vm, self, "cornerRadius", "F", v);
  (void)(dvm_set_field)(vm,self,"cornerRadii","[F",(union dvm_value) {
    0
  });
  ui_invalidate();
  RETV();
}

/* The renderer reads all four pairs; null clears corner rounding. */
static bool gd_setCornerRadii(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)nargs;
  (void)out;
  if (!ARG(0).l) (void)(dvm_set_field)(vm,self,"cornerRadius","F",(union dvm_value) {
    0
  });
  (void)(dvm_set_field)(vm, self, "cornerRadii", "[F", ARG(0));
  ui_invalidate();
  RETV();
}

static bool gd_setStroke(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)nargs;
  (void)out;
  rt_set_int(vm, self, "strokeWidth", ARG(0).i);
  rt_set_int(vm, self, "strokeColor", ARG(1).i);
  (void)(dvm_set_field)(vm,self,"dashWidth","F",(union dvm_value) {
    .f=nargs>=4 ? ARG(2).f : 0
  });
  (void)(dvm_set_field)(vm,self,"dashGap","F",(union dvm_value) {
    .f=nargs>=4 ? ARG(3).f : 0
  });
  ui_invalidate();
  RETV();
}

/* A ColorStateList paints with its default colour: this drawable is drawn
 * without a state set, which is the state list's fall-through entry. */
static bool gd_state_color(struct dvm *vm, dvm_ref list, int32_t *color)
{
  struct dvm_class *c = list ? dvm_object_class(vm, list) : NULL;
  struct dvm_method *m = c ? dvm_find_method(vm, c, "getDefaultColor", "()I") : NULL;
  union dvm_value r = {0};
  if (!list) {
    *color = 0; /* setColor((ColorStateList) null) clears the fill */
    return true;
  }
  if (!m || !dvm_call(vm, m, list, NULL, 0, &r)) return false;
  *color = r.i;
  return true;
}

static bool gd_setColorState(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  int32_t color;
  if (!gd_state_color(vm, ARG(0).l, &color)) return false;
  union dvm_value v = { .i = color };
  return gradient_set_color(vm, self, &v, 1, out);
}

static bool gd_setStrokeState(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  int32_t color;
  if (!gd_state_color(vm, ARG(1).l, &color)) return false;
  union dvm_value v[4] = { ARG(0), { .i = color }, ARG(2), ARG(3) };
  return gd_setStroke(vm, self, v, nargs, out);
}

static bool gd_setOrientation(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)nargs;
  (void)out;
  (void)(dvm_set_field)(vm, self, "orientation",
                      "Landroid/graphics/drawable/GradientDrawable$Orientation;",
                      ARG(0));
  RETV();
}

static bool gd_get_int(struct dvm *vm, dvm_ref self,
                       const union dvm_value *args, int nargs,
                       union dvm_value *out)
{
  (void)args;
  (void)nargs;
  const char *n = builtin_name(vm);
  RETI(rt_get_int(vm, self, dvm_streq(n,"getShape") ? "shape"
                  : dvm_streq(n,"getGradientType") ? "gradientType"
                  : "alpha"));
}

static bool gd_getCornerRadius(struct dvm *vm, dvm_ref self,
                               const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value v = { 0 };
  (void)(dvm_get_field)(vm, self, "cornerRadius", "F", &v);
  *out = v;
  return true;
}

static bool gd_setSize(struct dvm *vm, dvm_ref self,
                       const union dvm_value *args, int nargs,
                       union dvm_value *out)
{
  (void)nargs;
  (void)out;
  rt_set_int(vm, self, "width", ARG(0).i);
  rt_set_int(vm, self, "height", ARG(1).i);
  RETV();
}

static const struct rt_field rt_gradient_drawable_fields[] = {
  { "shape", "I" }, { "gradientType", "I" }, { "alpha", "I" },
  { "cornerRadius", "F" }, { "cornerRadii", "[F" },
  { "strokeWidth", "I" }, { "strokeColor", "I" }, { "colors", "[I" },
  { "orientation", "Landroid/graphics/drawable/GradientDrawable$Orientation;" },
  { "width", "I" }, { "height", "I" }, { "dashWidth", "F" }, { "dashGap", "F" },
  { "positions", "[F" },
  F_END
};
/*
 * License, v. 2.0. https://mozilla.org/MPL/2.0/
 */

/* GradientDrawable's bitmap Canvas renderer. Uses the Canvas matrix, clip and
 * source-over compositor already shared by the other drawable renderers. */
static bool gd_intrinsic(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                         int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI(rt_get_int(vm,self,builtin_is("getIntrinsicWidth") ? "width" : "height"));
}
static uint32_t gd_alpha(uint32_t color,unsigned alpha)
{
  return (color&0xffffffu)|((((color>>24)*(alpha+(alpha>>7)))>>8)<<24);
}

/* Distance to an ellipse boundary; offset strokes follow the curve's normal,
 * rather than substituting an ellipse with enlarged axes. */
static float gd_ellipse_distance(float x,float y,float a,float b)
{
  x=fabsf(x);
  y=fabsf(y);
  if (a<b) {
    float v=a;
    a=b;
    b=v;
    v=x;
    x=y;
    y=v;
  }
  double q=(double)x*x/((double)a*a)+(double)y*y/((double)b*b),cx,cy;
  if (fabsf(a-b)<0.00001f) return hypotf(x,y)-a;
  double ratio=((double)a/b)*((double)a/b),z0=(double)x/a,z1=(double)y/b;
  if (z1>1e-12) {
    double low=z1-1,high=q<1 ? 0 : hypot(ratio*z0,z1)-1;
    for (int i=0; i<48; ++i) {
      double mid=(low+high)*0.5,u=ratio*z0/(mid+ratio),v=z1/(mid+1);
      if (u*u+v*v>1) low=mid;
      else high=mid;
    }
    double root=(low+high)*0.5;
    cx=ratio*x/(root+ratio);
    cy=y/(root+1);
  } else {
    double limit=(double)a-(double)b*b/a;
    if (x<limit) {
      double f=x/limit;
      cx=a*f;
      cy=b*sqrt(fmax(0,1-f*f));
    }
    else {
      cx=a;
      cy=0;
    }
  }
  double distance=hypot(cx-x,cy-y);
  return (float)(q<=1 ? -distance : distance);
}
static bool gd_inside(const float box[4],const float radii[8],int shape,
                      float x,float y,float offset)
{
  float l=box[0]-offset,t=box[1]-offset,r=box[2]+offset,b=box[3]+offset;
  if (!(l<r && t<b) || x<l || x>=r || y<t || y>=b) return false;
  if (shape==1) {
    float a=(box[2]-box[0])*0.5f,bb=(box[3]-box[1])*0.5f;
    float dx=x-(box[0]+box[2])*0.5f,dy=y-(box[1]+box[3])*0.5f;
    if (fabsf(offset)<0.000001f) return dx*dx/(a*a)+dy*dy/(bb*bb)<=1;
    return gd_ellipse_distance(dx,dy,a,bb)<=offset;
  }
  for (int i=0; i<4; ++i) {
    float rx=radii[i*2],ry=radii[i*2+1];
    if (!(rx>0 && ry>0)) continue;
    bool right=i==1 || i==2,bottom=i>=2;
    float cx=right ? box[2]-rx : box[0]+rx,cy=bottom ? box[3]-ry : box[1]+ry;
    if ((right ? x>cx : x<cx) && (bottom ? y>cy : y<cy)) {
      float dx=x-cx,dy=y-cy;
      if (fabsf(offset)<0.000001f) return dx*dx/(rx*rx)+dy*dy/(ry*ry)<=1;
      return gd_ellipse_distance(dx,dy,rx,ry)<=offset;
    }
  }
  return true;
}
static uint32_t gd_sample(const uint32_t *colors,uint32_t count,const float *positions,
                          float position,uint32_t solid)
{
  if (!colors) return solid;
  position=fmaxf(0,fminf(1,position));
  uint32_t i=0;
  while (i+1<count && position>(positions ? positions[i+1] : (float)(i+1)/(count-1))) ++i;
  if (i+1==count) return colors[i];
  float start=positions ? positions[i] : (float)i/(count-1);
  float end=positions ? positions[i+1] : (float)(i+1)/(count-1);
  float f=end>start ? fmaxf(0,fminf(1,(position-start)/(end-start))) : 1;
  uint32_t color=0;
  for (int shift=0; shift<=24; shift+=8) {
    float a=(float)((colors[i]>>shift)&255),b=(float)((colors[i+1]>>shift)&255);
    color|=(uint32_t)(a+(b-a)*f+0.5f)<<shift;   /* channels are 0..255: round half up, no libm call */
  }
  return color;
}
static bool gd_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                    int nargs,union dvm_value *out)
{
  (void)nargs;
  dvm_ref canvas=ARG(0).l;
  if (!canvas) {
    dvm__throw(vm,"java/lang/NullPointerException","canvas");
    return false;
  }
  union dvm_value bounds= {0};
  if (!drawable_get_bounds(vm,self,NULL,0,&bounds)) return false;
  float stroke=fmaxf(0,rt_get_int(vm,self,"strokeWidth")),half=stroke*0.5f,box[4];
  for (int i=0; i<4; ++i) box[i]=(float)ui_int(vm,bounds.l,layer_edges[i])+(i<2 ? half : -half);
  if (!(box[0]<box[2] && box[1]<box[3])) RETV();
  int shape=rt_get_int(vm,self,"shape"),type=rt_get_int(vm,self,"gradientType");
  if (shape==3 || ui_float(vm,self,"dashWidth")>0) {
    dvm__throw(vm,"java/lang/UnsupportedOperationException","Canvas ring or dashed GradientDrawable rendering is not implemented");
    return false;
  }
  if (shape<0 || shape>3) RETV();
  union dvm_value filter= {0},colors_ref= {0},positions_ref= {0},radii_ref= {0},orientation= {0};
  (void)(dvm_get_field)(vm,self,"colorFilter","Landroid/graphics/ColorFilter;",&filter);
  struct color_filter_state filter_state;
  if(!color_filter_prepare(vm,filter.l,&filter_state)) return false;
  (void)(dvm_get_field)(vm,self,"colors","[I",&colors_ref);
  (void)(dvm_get_field)(vm,self,"positions","[F",&positions_ref);
  const uint32_t *colors=dvm_array_data(vm,colors_ref.l);
  uint32_t count=colors_ref.l ? dvm_array_length(vm,colors_ref.l) : 0;
  const float *positions=dvm_array_data(vm,positions_ref.l);
  if (colors && (count<2 || (positions && dvm_array_length(vm,positions_ref.l)!=count))) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","gradient colors or positions");
    return false;
  }
  float radii[8],radius=ui_float(vm,self,"cornerRadius"),w=box[2]-box[0],h=box[3]-box[1];
  radius=fminf(fmaxf(0,radius),fminf(w,h)*0.5f);
  for (int i=0; i<8; ++i) radii[i]=radius;
  (void)(dvm_get_field)(vm,self,"cornerRadii","[F",&radii_ref);
  if (radii_ref.l && shape==0) {
    if (dvm_array_length(vm,radii_ref.l)<8) {
      dvm__throw(vm,"java/lang/ArrayIndexOutOfBoundsException","radii needs eight values");
      return false;
    }
    const float *r=dvm_array_data(vm,radii_ref.l);
    float scale=1;
    for (int i=0; i<8; ++i) radii[i]=fmaxf(0,r[i]);
    const int pairs[4][2]= {{0,2},{6,4},{1,7},{3,5}};
    for (int i=0; i<4; ++i) {
      float sum=radii[pairs[i][0]]+radii[pairs[i][1]],extent=i<2 ? w : h;
      if (sum>extent) scale=fminf(scale,extent/sum);
    }
    for (int i=0; i<8; ++i) radii[i]*=scale;
  }
  (void)(dvm_get_field)(vm,self,"orientation","Landroid/graphics/drawable/GradientDrawable$Orientation;",&orientation);
  int ord=orientation.l ? ui_int(vm,orientation.l,"ordinal") : 0;
  static const int endpoints[8][4]= {{0,0,0,1},{1,0,0,1},{1,0,0,0},{1,1,0,0},{0,1,0,0},{0,1,1,0},{0,0,1,0},{0,0,1,1}};
  if (ord<0 || ord>=8) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","gradient orientation");
    return false;
  }
  float x0=box[0]+endpoints[ord][0]*w,y0=box[1]+endpoints[ord][1]*h;
  float dx=(endpoints[ord][2]-endpoints[ord][0])*w,dy=(endpoints[ord][3]-endpoints[ord][1])*h;
  if (colors && type!=0) {
    dvm__throw(vm,"java/lang/UnsupportedOperationException","Canvas radial or sweep GradientDrawable rendering is not implemented");
    return false;
  }
  struct rt_bitmap *dst=canvas_bitmap(vm,canvas);
  if (!dst) RETV();
  if (!bitmap_live(vm,dst)) return false;
  struct canvas_state *clip=canvas_state(vm,canvas);
  if (!clip) return false;
  float matrix[9],inverse[9];
  canvas_read_matrix(vm,canvas,matrix);
  if (!mat_invert(matrix,inverse)) RETV();
  int left=0,top=0,right=dst->w,bottom=dst->h;
  if (matrix[6]==0 && matrix[7]==0 && matrix[8]!=0) {
    float minx=INFINITY,miny=INFINITY,maxx=-INFINITY,maxy=-INFINITY;
    for (int i=0; i<4; ++i) {
      float px,py;
      mat_map(matrix,box[i&1 ? 2 : 0]+(i&1 ? half : -half),
              box[i&2 ? 3 : 1]+(i&2 ? half : -half),&px,&py);
      minx=fminf(minx,px);
      maxx=fmaxf(maxx,px);
      miny=fminf(miny,py);
      maxy=fmaxf(maxy,py);
    }
    left=(int)fmaxf(0,fminf(dst->w,floorf(minx)));
    right=(int)fmaxf(0,fminf(dst->w,ceilf(maxx)));
    top=(int)fmaxf(0,fminf(dst->h,floorf(miny)));
    bottom=(int)fmaxf(0,fminf(dst->h,ceilf(maxy)));
  }
  int limits[4];
  canvas_clip_limits(clip, dst, limits);
  if (left < limits[0]) left = limits[0];
  if (top < limits[1]) top = limits[1];
  if (right > limits[2]) right = limits[2];
  if (bottom > limits[3]) bottom = limits[3];
  unsigned alpha=(unsigned)rt_get_int(vm,self,"alpha")&255;
  uint32_t solid=(uint32_t)rt_get_int(vm,self,"color"),line=(uint32_t)rt_get_int(vm,self,"strokeColor");
  bool layer=shape!=2 && stroke>0 && (gd_alpha(line,alpha)>>24)>0 && (gd_alpha(line,alpha)>>24)<255 && alpha<255;
  uint32_t paint_line=color_filter_pixel(&filter_state,layer ? line : gd_alpha(line,alpha));
  /* The union of the two central strips lies entirely inside a rounded
   * rectangle. If a whole device pixel maps inside either strip, all 16
   * coverage samples have the same solid color; evaluate/blend it once.
   * Perspective and boundary pixels retain the exact sampling path below. */
  const bool solid_interior=shape==0 &&
                            inverse[6]==0 && inverse[7]==0 && inverse[8]!=0;
  /* A stroke straddles the box edge by half its width either way: stay that
   * far inside it.  A gradient is linear, so the mean of the 16 samples is
   * the value at the pixel centre (the stops are sampled there below). */
  const float margin=stroke>0 ? half+1.f : 0.f;
  float half_x=0,half_y=0;
  if(solid_interior) {
    half_x=(fabsf(inverse[0])+fabsf(inverse[1]))/(2*fabsf(inverse[8]));
    half_y=(fabsf(inverse[3])+fabsf(inverse[4]))/(2*fabsf(inverse[8]));
  }
  const float inner_left=box[0]+margin+fmaxf(radii[0],radii[6]);
  const float inner_right=box[2]-margin-fmaxf(radii[2],radii[4]);
  const float inner_top=box[1]+margin+fmaxf(radii[1],radii[3]);
  const float inner_bottom=box[3]-margin-fmaxf(radii[5],radii[7]);
  const uint32_t paint_solid=color_filter_pixel(&filter_state,gd_alpha(solid,alpha));
  for (int y=top; y<bottom; ++y) for (int x=left; x<right; ++x) {
      if (!canvas_clip_contains(clip,x+0.5f,y+0.5f)) continue;
      if(solid_interior) {
        float lx,ly;
        mat_map(inverse,x+.5f,y+.5f,&lx,&ly);
        if(lx-half_x>=box[0]+margin && lx+half_x<=box[2]-margin &&
            ly-half_y>=box[1]+margin && ly+half_y<=box[3]-margin &&
            ((lx-half_x>=inner_left && lx+half_x<=inner_right) ||
             (ly-half_y>=inner_top && ly+half_y<=inner_bottom))) {
          size_t pixel=(size_t)y*dst->w+x;
          uint32_t paint=paint_solid;
          if(colors) {
            float pos=((lx-x0)*dx+(ly-y0)*dy)/(dx*dx+dy*dy);
            paint=gd_sample(colors,count,positions,pos,solid);
            paint=color_filter_pixel(&filter_state,gd_alpha(paint,alpha));
          }
          dst->px[pixel]=canvas_src_over(paint,dst->px[pixel],!dst->has_alpha);
          continue;
        }
      }
      float accum[4]= {0};
      for (int sy=0; sy<4; ++sy) for (int sx=0; sx<4; ++sx) {
          float lx,ly;
          mat_map(inverse,x+(sx+0.5f)*0.25f,y+(sy+0.5f)*0.25f,&lx,&ly);
          if (!isfinite(lx) || !isfinite(ly)) continue;
          uint32_t sample=0;
          if (shape!=2 && gd_inside(box,radii,shape,lx,ly,0)) {
            float pos=colors ? ((lx-x0)*dx+(ly-y0)*dy)/(dx*dx+dy*dy) : 0;
            sample=gd_sample(colors,count,positions,pos,solid);
            if(!layer) sample=gd_alpha(sample,alpha);
            sample=color_filter_pixel(&filter_state,sample);
          }
          /* A fill-only drawable has no stroke boundary to evaluate. In
           * particular, avoid solving rounded/elliptical offsets for every
           * subpixel when those results cannot contribute to the image. */
          if (stroke>0) {
            bool edge=shape==2 ? lx>=box[0] && lx<box[2] && fabsf(ly-(box[1]+box[3])*0.5f)<half :
                      gd_inside(box,radii,shape,lx,ly,half) && !gd_inside(box,radii,shape,lx,ly,-half);
            if (edge) sample=canvas_src_over(paint_line,sample,false);
          }
          if (layer) sample=gd_alpha(sample,alpha);
          float a=(float)(sample>>24)/255.f;
          accum[3]+=a;
          for (int i=0; i<3; ++i) accum[i]+=((sample>>(16-i*8))&255)*a;
        }
      if (!(accum[3]>0)) continue;
      uint32_t src=(uint32_t)lroundf(accum[3]*255.f/16.f)<<24;
      for (int i=0; i<3; ++i) src|=(uint32_t)lroundf(accum[i]/accum[3])<<(16-i*8);
      size_t pixel=(size_t)y*dst->w+x;
      dst->px[pixel]=canvas_src_over(src,dst->px[pixel],!dst->has_alpha);
    }
  ++dst->gen;
  RETV();
}

static const struct rt_method rt_gradient_drawable_full[] = {
  M("<init>", "()V", gd_init),
  M("<init>",
  "(Landroid/graphics/drawable/GradientDrawable$Orientation;[I)V", gd_init),
  M("setColor", "(I)V", gradient_set_color),
  M("setShape", "(I)V", gd_set_int),
  M("getShape", "()I", gd_get_int),
  M("setGradientType", "(I)V", gd_set_int),
  M("getGradientType", "()I", gd_get_int),
  M("setAlpha", "(I)V", gd_set_int),
  M("getAlpha", "()I", gd_get_int),
  M("setCornerRadius", "(F)V", gd_setCornerRadius),
  M("getCornerRadius", "()F", gd_getCornerRadius),
  M("setCornerRadii", "([F)V", gd_setCornerRadii),
  M("setStroke", "(II)V", gd_setStroke),
  M("setStroke", "(IIFF)V", gd_setStroke),
  M("setColor", "(Landroid/content/res/ColorStateList;)V", gd_setColorState),
  M("setStroke", "(ILandroid/content/res/ColorStateList;)V", gd_setStrokeState),
  M("setStroke", "(ILandroid/content/res/ColorStateList;FF)V", gd_setStrokeState),
  M("setColors", "([I)V", gd_setColors),
  M("setColors", "([I[F)V", gd_setColors),
  M("draw", "(Landroid/graphics/Canvas;)V", gd_draw),
  M("getIntrinsicWidth", "()I", gd_intrinsic),
  M("getIntrinsicHeight", "()I", gd_intrinsic),
  M("setOrientation",
  "(Landroid/graphics/drawable/GradientDrawable$Orientation;)V",
  gd_setOrientation),
  M("setSize", "(II)V", gd_setSize),
  M_END,
};

static const struct rt_field rt_gd_orientation_sfields[] = {
  { "TOP_BOTTOM", "Landroid/graphics/drawable/GradientDrawable$Orientation;" },
  { "TR_BL", "Landroid/graphics/drawable/GradientDrawable$Orientation;" },
  { "RIGHT_LEFT", "Landroid/graphics/drawable/GradientDrawable$Orientation;" },
  { "BR_TL", "Landroid/graphics/drawable/GradientDrawable$Orientation;" },
  { "BOTTOM_TOP", "Landroid/graphics/drawable/GradientDrawable$Orientation;" },
  { "BL_TR", "Landroid/graphics/drawable/GradientDrawable$Orientation;" },
  { "LEFT_RIGHT", "Landroid/graphics/drawable/GradientDrawable$Orientation;" },
  { "TL_BR", "Landroid/graphics/drawable/GradientDrawable$Orientation;" },
  F_END
};

/* RotateDrawable uses the child's bounds and keeps its own interpolation
 * angle. Changing an endpoint invalidates but does not advance the level. */
static float rotate_float(struct dvm *vm,dvm_ref self,const char *field)
{
  union dvm_value v= {0};
  (void)(dvm_get_field)(vm,self,field,"F",&v);
  return v.f;
}
static void rotate_set_float(struct dvm *vm,dvm_ref self,const char *field,float value)
{
  (void)(dvm_set_field)(vm,self,field,"F",(union dvm_value) {
    .f=value
  });
}
static bool rotate_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(!drawable_init(vm,self,args,nargs,out)) return false;
  rotate_set_float(vm,self,"pivotX",0.5f);
  rotate_set_float(vm,self,"pivotY",0.5f);
  rotate_set_float(vm,self,"fromDegrees",0.0f);
  rotate_set_float(vm,self,"toDegrees",360.0f);
  rotate_set_float(vm,self,"currentDegrees",0.0f);
  (void)(dvm_set_field)(vm,self,"pivotXRelative","Z",(union dvm_value) {
    .i=1
  });
  (void)(dvm_set_field)(vm,self,"pivotYRelative","Z",(union dvm_value) {
    .i=1
  });
  RETV();
}
static bool rotate_property(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=builtin_name(vm);
  const char *field=strstr(name,"FromDegrees") ? "fromDegrees" :
                    strstr(name,"ToDegrees") ? "toDegrees" : strstr(name,"PivotX") ? "pivotX" : "pivotY";
  const bool relative=strstr(name,"Relative")!=NULL;
  if(relative) field=strstr(name,"PivotX") ? "pivotXRelative" : "pivotYRelative";
  union dvm_value v= {0};
  (void)(dvm_get_field)(vm,self,field,relative ? "Z" : "F",&v);
  if(!nargs) {
    if(relative) RETI(v.i);
    RETF(v.f);
  }
  bool changed=relative ? v.i!=(ARG(0).i!=0) : v.f!=ARG(0).f;
  if(changed) {
    v=ARG(0);
    if(relative)v.i=v.i!=0;
    (void)(dvm_set_field)(vm,self,field,relative ? "Z" : "F",v);
    if(!am_vcall(vm,self,"invalidateSelf","()V",NULL,0,out)) return false;
  }
  RETV();
}
static bool rotate_level(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value ignored= {0};
  if(!dc_level(vm,self,args,nargs,&ignored)) return false;
  float from=rotate_float(vm,self,"fromDegrees"),to=rotate_float(vm,self,"toDegrees");
  rotate_set_float(vm,self,"currentDegrees",from+(to-from)*(ARG(0).i/10000.0f));
  if(!am_vcall(vm,self,"invalidateSelf","()V",NULL,0,&ignored)) return false;
  RETI(1);
}
static bool rotate_draw(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  dvm_ref child=dc_current(vm,self);
  union dvm_value bounds= {0},saved= {0},ignored= {0};
  if(!am_vcall(vm,child,"getBounds","()Landroid/graphics/Rect;",NULL,0,&bounds)) return false;
  int32_t left=rt_get_int(vm,bounds.l,"left"),top=rt_get_int(vm,bounds.l,"top");
  float width=(float)rt_get_int(vm,bounds.l,"right")-(float)left;
  float height=(float)rt_get_int(vm,bounds.l,"bottom")-(float)top;
  union dvm_value relative_x= {0},relative_y= {0};
  (void)(dvm_get_field)(vm,self,"pivotXRelative","Z",&relative_x);
  (void)(dvm_get_field)(vm,self,"pivotYRelative","Z",&relative_y);
  float px=rotate_float(vm,self,"pivotX"),py=rotate_float(vm,self,"pivotY");
  union dvm_value rotation[3]= {{.f=rotate_float(vm,self,"currentDegrees")},
    {.f=left+(relative_x.i ? px*width : px)}, {.f=top+(relative_y.i ? py*height : py)}
  };
  if(!am_vcall(vm,ARG(0).l,"save","()I",NULL,0,&saved) ||
      !am_vcall(vm,ARG(0).l,"rotate","(FFF)V",rotation,3,&ignored) ||
      !am_vcall(vm,child,"draw","(Landroid/graphics/Canvas;)V",args,nargs,&ignored)) return false;
  return am_vcall(vm,ARG(0).l,"restoreToCount","(I)V",&saved,1,out);
}
static const struct rt_field rt_rotate_fields[]= {
  {"fromDegrees","F"},{"toDegrees","F"},{"currentDegrees","F"},
  {"pivotX","F"},{"pivotY","F"},{"pivotXRelative","Z"},{"pivotYRelative","Z"},F_END
};
static const struct rt_method rt_rotate_drawable[]= {
  M("<init>","()V",rotate_init),M("draw","(Landroid/graphics/Canvas;)V",rotate_draw),
  M("onLevelChange","(I)Z",rotate_level),
  M("getFromDegrees","()F",rotate_property),M("setFromDegrees","(F)V",rotate_property),
  M("getToDegrees","()F",rotate_property),M("setToDegrees","(F)V",rotate_property),
  M("getPivotX","()F",rotate_property),M("setPivotX","(F)V",rotate_property),
  M("getPivotY","()F",rotate_property),M("setPivotY","(F)V",rotate_property),
  M("isPivotXRelative","()Z",rotate_property),M("setPivotXRelative","(Z)V",rotate_property),
  M("isPivotYRelative","()Z",rotate_property),M("setPivotYRelative","(Z)V",rotate_property),M_END
};

/* AnimatedRotateDrawable advances only through its scheduled Runnable; draw
 * observes the current frame. Timing and visibility follow Android's wrapper. */
static bool animated_rotate_next(struct dvm *vm,dvm_ref self,bool schedule)
{
  union dvm_value action= {0},ignored= {0};
  (void)(dvm_get_field)(vm,self,"nextFrame","Ljava/lang/Runnable;",&action);
  if(!action.l) return true;
  if(!am_vcall(vm,self,"unscheduleSelf","(Ljava/lang/Runnable;)V",&action,1,&ignored)) return false;
  if(!schedule) return true;
  union dvm_value a[]= {action,{.j=(int64_t)(luna_os_uptime_ns()/1000000ULL)+rt_get_int(vm,self,"frameDuration")}};
  return am_vcall(vm,self,"scheduleSelf","(Ljava/lang/Runnable;J)V",a,2,&ignored);
}
static bool animated_rotate_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(!rotate_init(vm,self,args,nargs,out)) return false;
  rotate_set_float(vm,self,"pivotX",0);
  rotate_set_float(vm,self,"pivotY",0);
  (void)(dvm_set_field)(vm,self,"pivotXRelative","Z",(union dvm_value) {
    0
  });
  (void)(dvm_set_field)(vm,self,"pivotYRelative","Z",(union dvm_value) {
    0
  });
  rt_set_int(vm,self,"framesCount",12);
  rt_set_int(vm,self,"frameDuration",150);
  rt_set_int(vm,self,"running",0);
  dvm_ref action=dvm_new_object(vm,dvm_find_class(vm,"lunaria/AnimatedRotateFrame"));
  if(!action) return false;
  (void)(dvm_set_field)(vm,action,"owner","Landroid/graphics/drawable/AnimatedRotateDrawable;",(union dvm_value) {
    .l=self
  });
  (void)(dvm_set_field)(vm,self,"nextFrame","Ljava/lang/Runnable;",(union dvm_value) {
    .l=action
  });
  RETV();
}
static bool animated_rotate_control(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=builtin_name(vm);
  if(dvm_streq(name,"isRunning")) RETI(rt_get_int(vm,self,"running"));
  if(dvm_streq(name,"setFramesCount") || dvm_streq(name,"setFramesDuration")) {
    rt_set_int(vm,self,dvm_streq(name,"setFramesCount") ? "framesCount" : "frameDuration",ARG(0).i);
    RETV();
  }
  bool start=dvm_streq(name,"start");
  if(start && rt_get_int(vm,self,"running")) RETV();
  rt_set_int(vm,self,"running",start);
  if(!animated_rotate_next(vm,self,start)) return false;
  RETV();
}
static bool animated_rotate_visible(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(!dc_visible(vm,self,args,nargs,out)) return false;
  bool changed=out->i!=0;
  if(!ARG(0).i) return animated_rotate_next(vm,self,false);
  if(changed || ARG(1).i) {
    rotate_set_float(vm,self,"currentDegrees",0);
    if(!animated_rotate_next(vm,self,true)) return false;
  }
  out->i=changed;
  return true;
}
static bool animated_rotate_frame(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value owner= {0},ignored= {0};
  (void)(dvm_get_field)(vm,self,"owner","Landroid/graphics/drawable/AnimatedRotateDrawable;",&owner);
  if(!owner.l) RETV();
  float increment=360.0f/(float)rt_get_int(vm,owner.l,"framesCount");
  float degrees=rotate_float(vm,owner.l,"currentDegrees")+increment;
  if(degrees>360.0f-increment) degrees=0;
  rotate_set_float(vm,owner.l,"currentDegrees",degrees);
  if(!am_vcall(vm,owner.l,"invalidateSelf","()V",NULL,0,&ignored) ||
      !animated_rotate_next(vm,owner.l,true)) return false;
  RETV();
}
static const struct rt_field rt_animated_rotate_fields[]= {
  {"fromDegrees","F"},{"toDegrees","F"},{"currentDegrees","F"},
  {"pivotX","F"},{"pivotY","F"},{"pivotXRelative","Z"},{"pivotYRelative","Z"},
  {"framesCount","I"},{"frameDuration","I"},{"running","I"},{"nextFrame","Ljava/lang/Runnable;"},F_END
};
static const struct rt_field rt_animated_rotate_frame_fields[]= {
  {"owner","Landroid/graphics/drawable/AnimatedRotateDrawable;"},F_END
};
static const struct rt_method rt_animated_rotate_frame[]= {M("run","()V",animated_rotate_frame),M_END};
static const char *const rt_animated_rotate_interfaces[]= {"Landroid/graphics/drawable/Animatable;",NULL};
static const struct rt_method rt_animatable[]= {
  {"start","()V",NULL,DEX_ACC_PUBLIC|DEX_ACC_ABSTRACT},
  {"stop","()V",NULL,DEX_ACC_PUBLIC|DEX_ACC_ABSTRACT},
  {"isRunning","()Z",NULL,DEX_ACC_PUBLIC|DEX_ACC_ABSTRACT},M_END
};
static const struct rt_method rt_animated_rotate[]= {
  M("<init>","()V",animated_rotate_init),M("draw","(Landroid/graphics/Canvas;)V",rotate_draw),
  M("start","()V",animated_rotate_control),M("stop","()V",animated_rotate_control),
  M("isRunning","()Z",animated_rotate_control),M("setVisible","(ZZ)Z",animated_rotate_visible),
  M("setFramesCount","(I)V",animated_rotate_control),M("setFramesDuration","(I)V",animated_rotate_control),M_END
};
