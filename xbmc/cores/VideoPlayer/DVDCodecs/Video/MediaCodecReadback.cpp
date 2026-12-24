/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "MediaCodecReadback.h"

#include "ServiceBroker.h"
#include "rendering/capture/CaptureHandle.h"
#include "rendering/capture/CapturePixels.h"
#include "rendering/capture/CaptureService.h"
#include "utils/log.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>

using namespace KODI::RENDERING::CAPTURE;
using namespace KODI::VIDEO::GEOMETRY;
using namespace std::chrono_literals;

namespace
{

//! \brief MediaCodec queues a released picture to the surface asynchronously. Until it has, the
//! surface still holds the picture from before the flush.
constexpr auto SETTLE_TIME = 100ms;

//! \brief Every copy costs the render thread time, and live detection needs only a few a second.
constexpr auto REST_TIME = 200ms;

//! \brief A copy nobody took shows a picture long gone once live detection reads again.
constexpr auto STALE_TIME = 1000ms;

constexpr auto RETRY_INTERVAL = 1000ms;

//! \brief The capture service retries a continuous capture silently, so a surface that cannot be
//! read shows only as copies that never come.
constexpr auto DELIVERY_TIMEOUT = 5000ms;

//! \brief Protected content fails every time, so there is no point in asking forever.
constexpr unsigned int MAX_FAILURES = 5;

//! \brief Convert to what the detector reads, in the signal range it assumes for the stream.
void ConvertToYuv(
    const uint8_t* bgra, int stride, const ReducedSize& size, bool fullRange, ReducedFrame& frame)
{
  const float lumaScale = fullRange ? 1.0f : 219.0f / 255.0f;
  const float lumaOffset = fullRange ? 0.0f : 16.0f;
  const float chromaScale = fullRange ? 1.0f : 224.0f / 255.0f;

  const auto toByte = [](float value)
  { return static_cast<uint8_t>(std::clamp(value + 0.5f, 0.0f, 255.0f)); };

  const size_t lumaSize = static_cast<size_t>(size.width) * size.height;
  frame.width = size.width;
  frame.height = size.height;
  frame.y.resize(lumaSize);
  frame.u.resize(lumaSize / 4);
  frame.v.resize(lumaSize / 4);

  for (unsigned int row = 0; row < size.height; row += 2)
  {
    for (unsigned int column = 0; column < size.width; column += 2)
    {
      float blueSum = 0.0f;
      float redSum = 0.0f;
      float lumaSum = 0.0f;
      for (const unsigned int y : {row, row + 1})
      {
        for (const unsigned int x : {column, column + 1})
        {
          const uint8_t* pixel = bgra + static_cast<std::ptrdiff_t>(y) * stride + x * 4;
          const float blue = pixel[0];
          const float green = pixel[1];
          const float red = pixel[2];
          const float luma = 0.2126f * red + 0.7152f * green + 0.0722f * blue;

          frame.y[static_cast<size_t>(y) * size.width + x] = toByte(lumaOffset + luma * lumaScale);
          blueSum += blue;
          redSum += red;
          lumaSum += luma;
        }
      }

      const size_t index = static_cast<size_t>(row / 2) * (size.width / 2) + column / 2;
      frame.u[index] = toByte(128.0f + (blueSum - lumaSum) / 4.0f / 1.8556f * chromaScale);
      frame.v[index] = toByte(128.0f + (redSum - lumaSum) / 4.0f / 1.5748f * chromaScale);
    }
  }
}

} // unnamed namespace

CMediaCodecReadback::CMediaCodecReadback(bool fullRange) : m_fullRange(fullRange)
{
}

CMediaCodecReadback::~CMediaCodecReadback() = default;

ReductionResult CMediaCodecReadback::Reduce(ReducedFrame& reduction,
                                            unsigned int sourceWidth,
                                            unsigned int sourceHeight,
                                            unsigned int targetWidth)
{
  const ReducedSize size = ReductionOutputSize(sourceWidth, sourceHeight, targetWidth);
  if (size.width == 0 || size.height == 0)
    return ReductionResult::Unsupported;

  std::unique_lock lock(m_section);
  const auto now = std::chrono::steady_clock::now();

  if (m_ready)
  {
    m_ready = false;
    if (now - m_lastDelivery < STALE_TIME)
    {
      std::swap(reduction, m_frame);
      return ReductionResult::Produced;
    }
  }

  if (m_capture && now - m_lastDelivery >= DELIVERY_TIMEOUT)
    Fail(now);

  if (m_failures >= MAX_FAILURES)
    return ReductionResult::Unsupported;

  if (!m_capture && m_wholeFrameVisible && m_firstRendered &&
      now - *m_firstRendered >= SETTLE_TIME && now - m_lastFailure >= RETRY_INTERVAL &&
      now - m_lastDelivery >= REST_TIME)
  {
    m_lastDelivery = now;
    Start(size);
  }

  return ReductionResult::Pending;
}

void CMediaCodecReadback::Start(const ReducedSize& size)
{
  const auto captureService = CServiceBroker::GetCaptureService();
  if (!captureService)
    return;

  // Continuous, as a one-shot would force the GUI to redraw on every frame until it is served.
  CaptureSpec spec;
  spec.content = CaptureContent::VIDEO;
  spec.cadence = CaptureCadence::CONTINUOUS;
  spec.width = size.width;
  spec.height = size.height;

  m_capture = captureService->Submit(
      spec,
      [weak = weak_from_this(), generation = m_generation](const CaptureResult& result)
      {
        if (const auto self = weak.lock())
          self->OnCapture(generation, result);
      });
}

void CMediaCodecReadback::Stop()
{
  ++m_generation;
  m_capture.reset();
  m_ready = false;
}

void CMediaCodecReadback::Fail(std::chrono::steady_clock::time_point now)
{
  Stop();
  m_lastFailure = now;
  if (++m_failures == MAX_FAILURES)
    CLog::LogF(LOGWARNING, "giving up after {} failed captures of the video surface", m_failures);
}

void CMediaCodecReadback::OnCapture(unsigned int generation, const CaptureResult& result)
{
  {
    // One copy per capture, ended before the conversion so that the renderer starts no further
    // copy meanwhile. Reduce() asks for the next one after REST_TIME.
    std::unique_lock lock(m_section);
    if (generation != m_generation)
      return;

    m_capture.reset();
    generation = ++m_generation;
    m_lastDelivery = std::chrono::steady_clock::now();
  }

  ReducedFrame frame;
  if (result.pixels)
  {
    const CScopedCapturePixels pixels(*result.pixels);
    if (pixels.data())
      ConvertToYuv(CaptureSrcRow0(pixels.data(), result.stride, result.height), result.stride,
                   {result.width, result.height}, m_fullRange, frame);
  }

  std::unique_lock lock(m_section);
  if (generation != m_generation)
    return;

  const auto now = std::chrono::steady_clock::now();
  if (frame.y.empty())
  {
    Fail(now);
    return;
  }

  m_failures = 0;
  m_lastDelivery = now;
  std::swap(m_frame, frame);
  m_ready = true;
}

void CMediaCodecReadback::OnFrameRendered()
{
  std::unique_lock lock(m_section);
  if (!m_firstRendered)
    m_firstRendered = std::chrono::steady_clock::now();
}

void CMediaCodecReadback::SetWholeFrameVisible(bool visible)
{
  std::unique_lock lock(m_section);
  if (m_wholeFrameVisible == visible)
    return;

  m_wholeFrameVisible = visible;
  Stop();
}

void CMediaCodecReadback::Reset()
{
  std::unique_lock lock(m_section);
  Stop();
  m_failures = 0;
  m_firstRendered.reset();
  m_lastDelivery = {};
}
