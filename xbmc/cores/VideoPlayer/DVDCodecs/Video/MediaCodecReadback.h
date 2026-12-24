/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/VideoPlayer/Buffers/VideoBuffer.h"
#include "rendering/capture/CaptureTypes.h"
#include "threads/CriticalSection.h"
#include "video/geometry/FrameReduction.h"

#include <chrono>
#include <memory>
#include <optional>

namespace KODI::RENDERING::CAPTURE
{
class CCaptureHandle;
}

/*!
 * \brief Reads small copies of what MediaCodec has rendered to the video surface.
 *
 * A decoded picture is readable only once it is on the surface, so a copy shows the picture on
 * screen rather than the one just decoded. The copies come from the capture service, at the pace
 * the renderer serves them, and are never waited for. One instance serves a whole buffer pool.
 */
class CMediaCodecReadback : public std::enable_shared_from_this<CMediaCodecReadback>
{
public:
  //! \param fullRange the signal range the detector will assume for the stream
  explicit CMediaCodecReadback(bool fullRange);
  ~CMediaCodecReadback();

  //! \brief Hand out the latest copy, and keep the capture running.
  ReductionResult Reduce(KODI::VIDEO::GEOMETRY::ReducedFrame& reduction,
                         unsigned int sourceWidth,
                         unsigned int sourceHeight,
                         unsigned int targetWidth);

  //! \brief A picture was released to the surface.
  void OnFrameRendered();

  //! \brief A capture holds only the visible part, which says nothing about the frame's edges
  //! once zoom has pushed them off the screen.
  void SetWholeFrameVisible(bool visible);

  //! \brief The decoder was flushed. What is on the surface predates the pictures to come.
  void Reset();

private:
  void Start(const KODI::VIDEO::GEOMETRY::ReducedSize& size);
  void Stop();
  void Fail(std::chrono::steady_clock::time_point now);
  void OnCapture(unsigned int generation, const KODI::RENDERING::CAPTURE::CaptureResult& result);

  const bool m_fullRange;

  CCriticalSection m_section;
  std::unique_ptr<KODI::RENDERING::CAPTURE::CCaptureHandle> m_capture;
  unsigned int m_generation{0}; //!< bumped by Stop(), so that late deliveries are dropped
  KODI::VIDEO::GEOMETRY::ReducedFrame m_frame;
  bool m_ready{false}; //!< m_frame holds a copy nobody has taken yet
  bool m_wholeFrameVisible{false};
  unsigned int m_failures{0}; //!< in a row
  std::optional<std::chrono::steady_clock::time_point> m_firstRendered; //!< since Reset()
  std::chrono::steady_clock::time_point m_lastTaken{};
  std::chrono::steady_clock::time_point m_lastDelivery{};
  std::chrono::steady_clock::time_point m_lastFailure{};
};
