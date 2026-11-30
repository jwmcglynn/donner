/// @file
/// The `svg_video` example's AV1 decoder, implemented with dav1d behind \ref VideoDecoder.

#include <cstring>
#include <memory>

#include "dav1d/dav1d.h"
#include "examples/svg_video_media.h"

namespace donner::example {
namespace {

class Av1Decoder final : public VideoDecoder {
public:
  Av1Decoder(Dav1dContext* context, Vector2i dimensions)
      : context_(context), dimensions_(dimensions) {}

  ~Av1Decoder() override { dav1d_close(&context_); }

  Av1Decoder(const Av1Decoder&) = delete;
  Av1Decoder& operator=(const Av1Decoder&) = delete;

  bool decode(std::span<const std::uint8_t> frame,
              std::vector<DecodedPicture>& pictures) override {
    Dav1dData data{};
    std::uint8_t* buffer = dav1d_data_create(&data, frame.size());
    if (buffer == nullptr) {
      return false;
    }
    std::memcpy(buffer, frame.data(), frame.size());
    bool ok = true;
    while (ok && data.sz > 0) {
      const int sent = dav1d_send_data(context_, &data);
      if (sent < 0 && sent != DAV1D_ERR(EAGAIN)) {
        ok = false;
        break;
      }
      // Data still pending means the decoder is waiting for its output to be taken; a decoder that
      // refuses data while holding no output would never make progress, so that is an error.
      const std::size_t before = pictures.size();
      ok = takePictures(pictures);
      if (ok && sent == DAV1D_ERR(EAGAIN) && pictures.size() == before) {
        ok = false;
      }
    }
    dav1d_data_unref(&data);
    return ok;
  }

  bool flush(std::vector<DecodedPicture>& pictures) override { return takePictures(pictures); }

private:
  /// Takes every picture the decoder has ready. @return False on a decoder error or a picture
  /// this example cannot convert.
  bool takePictures(std::vector<DecodedPicture>& pictures) {
    while (true) {
      Dav1dPicture picture{};
      const int got = dav1d_get_picture(context_, &picture);
      if (got == DAV1D_ERR(EAGAIN)) {
        return true;
      }
      if (got < 0) {
        return false;
      }
      const bool converted = copyPicture(picture, pictures);
      dav1d_picture_unref(&picture);
      if (!converted) {
        return false;
      }
    }
  }

  bool copyPicture(const Dav1dPicture& picture, std::vector<DecodedPicture>& pictures) const {
    if (picture.p.layout != DAV1D_PIXEL_LAYOUT_I420 || picture.p.bpc != 8 ||
        picture.p.w != dimensions_.x || picture.p.h != dimensions_.y) {
      return false;
    }
    DecodedPicture out;
    out.dimensions = dimensions_;
    const int width = dimensions_.x;
    const int height = dimensions_.y;
    const int chromaWidth = (width + 1) / 2;
    const int chromaHeight = (height + 1) / 2;
    out.y.resize(static_cast<std::size_t>(width) * height);
    out.u.resize(static_cast<std::size_t>(chromaWidth) * chromaHeight);
    out.v.resize(out.u.size());
    const auto copyPlane = [](std::uint8_t* destination, const void* source, std::ptrdiff_t stride,
                              int planeWidth, int planeHeight) {
      for (int row = 0; row < planeHeight; ++row) {
        std::memcpy(destination + static_cast<std::size_t>(row) * planeWidth,
                    static_cast<const std::uint8_t*>(source) + row * stride, planeWidth);
      }
    };
    copyPlane(out.y.data(), picture.data[0], picture.stride[0], width, height);
    copyPlane(out.u.data(), picture.data[1], picture.stride[1], chromaWidth, chromaHeight);
    copyPlane(out.v.data(), picture.data[2], picture.stride[1], chromaWidth, chromaHeight);
    const Dav1dSequenceHeader* sequence = picture.seq_hdr;
    out.matrix = sequence != nullptr && (sequence->mtrx == DAV1D_MC_BT601 ||
                                         sequence->mtrx == DAV1D_MC_BT470BG)
                     ? YuvMatrix::Bt601
                     : YuvMatrix::Bt709;
    out.fullRange = sequence != nullptr && sequence->color_range != 0;
    pictures.push_back(std::move(out));
    return true;
  }

  Dav1dContext* context_;
  Vector2i dimensions_;
};

}  // namespace

std::unique_ptr<VideoDecoder> CreateAv1Decoder(Vector2i dimensions) {
  //! [decoder_settings]
  Dav1dSettings settings;
  dav1d_default_settings(&settings);
  // One thread and one frame of delay: each compressed frame yields its picture at once, and the
  // decoder keeps the fewest pictures in flight.
  settings.n_threads = 1;
  settings.max_frame_delay = 1;
  // Refuse any frame larger than the size the container declared, so a hostile stream cannot make
  // the decoder allocate more than that.
  settings.frame_size_limit = static_cast<unsigned>(dimensions.x) * static_cast<unsigned>(dimensions.y);
  settings.all_layers = 0;
  //! [decoder_settings]
  Dav1dContext* context = nullptr;
  if (dav1d_open(&context, &settings) < 0 || context == nullptr) {
    return nullptr;
  }
  return std::make_unique<Av1Decoder>(context, dimensions);
}

}  // namespace donner::example
