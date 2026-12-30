// Encodes, decodes and scales an image.
//
//   libwebp <image.ppm>         benchmark
//   libwebp <image.ppm> test    prints checksums of many different settings,
//                               and fails if lossless images are not lossless

#include "bench.h"
#include "src/dsp/cpu.h"
#include "src/dsp/dsp.h"
#include "src/webp/decode.h"
#include "src/webp/encode.h"
#include <stdlib.h>
#include <string.h>

// Not declared in a header. Null turns off all SIMD code.
extern VP8CPUInfo VP8GetCPUInfo;

typedef struct {
  int Width, Height;
  uint8_t *Rgba;
} Image;

static void fail(const char *Message) {
  fprintf(stderr, "libwebp: %s\n", Message);
  exit(1);
}

/// Scales the photo to the wanted size and adds some noise, a gradient of alpha
/// values and a few flat areas. libwebp must not be used here: it is what we
/// test.
static Image makeImage(const char *Path, int Width, int Height) {
  int W, H, Max;
  FILE *File = fopen(Path, "rb");
  if (!File || fscanf(File, "P6 %d %d %d", &W, &H, &Max) != 3 ||
      fgetc(File) == EOF)
    fail("could not read the image");
  uint8_t *Photo = malloc(W * H * 3);
  if (fread(Photo, 3, W * H, File) != (size_t)(W * H))
    fail("could not read the image");
  fclose(File);

  Image I = {Width, Height, malloc(Width * Height * 4)};
  uint64_t State = 1;
  for (int Y = 0; Y != Height; ++Y) {
    for (int X = 0; X != Width; ++X) {
      uint8_t *Pixel = I.Rgba + (Y * Width + X) * 4;
      const uint64_t Random = bench_random(&State) >> 32;
      const int IsFlat = X / 32 % 5 == 0 && Y / 32 % 3 == 0;
      const double PX = (double)X * (W - 1) / Width;
      const double PY = (double)Y * (H - 1) / Height;
      const uint8_t *P = Photo + ((int)PY * W + (int)PX) * 3;
      const double FX = PX - (int)PX, FY = PY - (int)PY;
      for (int C = 0; C != 3; ++C) {
        const double Value =
            (P[C] * (1 - FX) + P[C + 3] * FX) * (1 - FY) +
            (P[C + W * 3] * (1 - FX) + P[C + W * 3 + 3] * FX) * FY;
        const int Noisy = (int)Value + (int)(Random >> C * 4 & 7) - 4;
        Pixel[C] = IsFlat ? 200 : Noisy < 0 ? 0 : Noisy > 255 ? 255 : Noisy;
      }
      Pixel[3] = Y < Height / 2 ? 255 : 255 - (X * 255 / Width);
    }
  }
  free(Photo);
  return I;
}

typedef struct {
  const Image *Source;
  WebPConfig Config;
  WebPMemoryWriter Out;
  int UseAlpha;
} Encoding;

static void encode(void *Context) {
  Encoding *E = Context;
  WebPPicture Picture;
  if (!WebPPictureInit(&Picture))
    fail("wrong version");
  Picture.width = E->Source->Width;
  Picture.height = E->Source->Height;
  Picture.use_argb = E->Config.lossless || E->Config.use_sharp_yuv;
  const int Ok =
      E->UseAlpha
          ? WebPPictureImportRGBA(&Picture, E->Source->Rgba, Picture.width * 4)
          : WebPPictureImportRGBX(&Picture, E->Source->Rgba, Picture.width * 4);
  WebPMemoryWriterClear(&E->Out);
  WebPMemoryWriterInit(&E->Out);
  Picture.writer = WebPMemoryWrite;
  Picture.custom_ptr = &E->Out;
  if (!Ok || !WebPEncode(&E->Config, &Picture))
    fail("could not encode");
  WebPPictureFree(&Picture);
}

static Encoding makeEncoding(const Image *Source, int Lossless, float Quality,
                             int Method) {
  Encoding E;
  memset(&E, 0, sizeof(E));
  E.Source = Source;
  if (!WebPConfigInit(&E.Config))
    fail("wrong version");
  E.Config.lossless = Lossless;
  E.Config.exact = Lossless;
  E.Config.quality = Quality;
  E.Config.method = Method;
  WebPMemoryWriterInit(&E.Out);
  return E;
}

typedef struct {
  const WebPMemoryWriter *Data;
  WEBP_CSP_MODE Mode;
  int Width, Height; // scaled to this if not 0
  uint64_t Checksum;
} Decoding;

/// Decodes into a buffer that is reused. Sets the checksum if it is 0.
static void decode(void *Context) {
  static uint8_t Buffer[2048 * 2048 * 4];
  Decoding *D = Context;
  WebPDecoderConfig Config;
  if (!WebPInitDecoderConfig(&Config) ||
      WebPGetFeatures(D->Data->mem, D->Data->size, &Config.input) !=
          VP8_STATUS_OK)
    fail("could not decode");
  int Width = Config.input.width, Height = Config.input.height;
  if (D->Width) {
    Config.options.use_scaling = 1;
    Config.options.scaled_width = Width = D->Width;
    Config.options.scaled_height = Height = D->Height;
  }
  Config.output.colorspace = D->Mode;
  Config.output.is_external_memory = 1;
  size_t Size;
  if (D->Mode < MODE_YUV) {
    const int Bytes = D->Mode == MODE_RGB || D->Mode == MODE_BGR ? 3
                      : D->Mode == MODE_RGB_565 || D->Mode == MODE_RGBA_4444 ||
                              D->Mode == MODE_rgbA_4444
                          ? 2
                          : 4;
    Config.output.u.RGBA.rgba = Buffer;
    Config.output.u.RGBA.stride = Width * Bytes;
    Config.output.u.RGBA.size = Size = (size_t)Width * Height * Bytes;
  } else {
    const int Luma = Width * Height, Half = (Width + 1) / 2;
    const int Chroma = Half * ((Height + 1) / 2);
    WebPYUVABuffer *B = &Config.output.u.YUVA;
    B->y = Buffer;
    B->u = B->y + Luma;
    B->v = B->u + Chroma;
    B->a = B->v + Chroma;
    B->y_stride = B->a_stride = Width;
    B->u_stride = B->v_stride = Half;
    B->y_size = B->a_size = Luma;
    B->u_size = B->v_size = Chroma;
    Size = 2 * (size_t)(Luma + Chroma) - (D->Mode == MODE_YUV ? Luma : 0);
  }
  if (Size > sizeof(Buffer))
    fail("the image is too large");
  if (WebPDecode(D->Data->mem, D->Data->size, &Config) != VP8_STATUS_OK)
    fail("could not decode");
  if (D->Checksum == 0)
    D->Checksum = bench_hash(1, Buffer, Size);
}

static void benchmark(const Image *Source) {
  Encoding Lossy = makeEncoding(Source, 0, 75, 4);
  Encoding Fast = makeEncoding(Source, 0, 75, 0);
  Encoding Sharp = makeEncoding(Source, 0, 75, 2);
  Sharp.Config.use_sharp_yuv = 1;
  Encoding Lossless = makeEncoding(Source, 1, 25, 2);
  Lossless.UseAlpha = 1;
  struct {
    const char *Name;
    Encoding *E;
  } Encodings[] = {{"Encode lossy", &Lossy},
                   {"Encode lossy, fastest", &Fast},
                   {"Encode lossy, sharp YUV", &Sharp},
                   {"Encode lossless", &Lossless}};
  for (size_t I = 0; I != sizeof(Encodings) / sizeof(*Encodings); ++I) {
    Encoding *E = Encodings[I].E;
    encode(E);
    bench_run(Encodings[I].Name, encode, E,
              bench_hash(0, E->Out.mem, E->Out.size));
  }
  const int Width = Source->Width, Height = Source->Height;
  struct {
    const char *Name;
    Decoding D;
  } Decodings[] = {
      {"Decode lossy to RGBA", {&Lossy.Out, MODE_RGBA, 0, 0, 0}},
      {"Decode lossy to YUV", {&Lossy.Out, MODE_YUV, 0, 0, 0}},
      {"Decode lossy, smaller",
       {&Lossy.Out, MODE_RGBA, Width / 3, Height / 3, 0}},
      {"Decode lossless to BGRA", {&Lossless.Out, MODE_BGRA, 0, 0, 0}},
      {"Decode lossless to RGB", {&Lossless.Out, MODE_RGB, 0, 0, 0}}};
  for (size_t I = 0; I != sizeof(Decodings) / sizeof(*Decodings); ++I) {
    Decoding *D = &Decodings[I].D;
    decode(D);
    bench_run(Decodings[I].Name, decode, D, D->Checksum);
  }
}

static void test(const char *Path) {
  // Odd sizes, so that the code for the rest of a row runs too.
  static const int Sizes[][2] = {
      {1, 1}, {17, 33}, {64, 64}, {131, 77}, {255, 129}};
  const VP8CPUInfo Detected = VP8GetCPUInfo;
  for (int UseSimd = 0; UseSimd != 2; ++UseSimd) {
    VP8GetCPUInfo = UseSimd ? Detected : NULL;
    for (size_t S = 0; S != sizeof(Sizes) / sizeof(*Sizes); ++S) {
      const Image Source = makeImage(Path, Sizes[S][0], Sizes[S][1]);
      for (int Setting = 0; Setting != 28; ++Setting) {
        const int Lossless = Setting % 2, Method = Setting / 2 % 7;
        Encoding E = makeEncoding(&Source, Lossless, Setting * 3.5f, Method);
        E.UseAlpha = Setting / 14;
        E.Config.use_sharp_yuv = !Lossless && Setting % 4 == 0;
        E.Config.filter_type = Setting / 4 % 2;
        E.Config.filter_strength = Setting * 3;
        encode(&E);
        printf("%d %dx%d %d encoded %016llx\n", UseSimd, Source.Width,
               Source.Height, Setting,
               (unsigned long long)bench_hash(0, E.Out.mem, E.Out.size));
        for (int Mode = 0; Mode != MODE_LAST; ++Mode) {
          for (int Scale = 0; Scale != 3; ++Scale) {
            Decoding D = {&E.Out, (WEBP_CSP_MODE)Mode, 0, 0, 0};
            if (Scale) {
              D.Width =
                  Scale == 1 ? (Source.Width + 2) / 3 : Source.Width * 7 / 4;
              D.Height =
                  Scale == 1 ? (Source.Height + 1) / 2 : Source.Height * 5 / 3;
            }
            decode(&D);
            printf("%d %dx%d %d mode %d scale %d %016llx\n", UseSimd,
                   Source.Width, Source.Height, Setting, Mode, Scale,
                   (unsigned long long)D.Checksum);
            if (Lossless && E.UseAlpha && Mode == MODE_RGBA && !Scale &&
                D.Checksum != bench_hash(1, Source.Rgba,
                                         Source.Width * Source.Height * 4))
              fail("a lossless image changed");
          }
        }
        WebPMemoryWriterClear(&E.Out);
      }
      free(Source.Rgba);
    }
  }
}

int main(int Argc, char **Argv) {
  if (Argc < 2)
    fail("no image");
  if (Argc > 2) {
    test(Argv[1]);
    return 0;
  }
  const Image Source = makeImage(Argv[1], 512, 512);
  benchmark(&Source);
  return 0;
}
