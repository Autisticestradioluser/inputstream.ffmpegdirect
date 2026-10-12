/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "TimeshiftStream.h"

#include "../utils/Log.h"

#include <chrono>
#include <thread>

#ifndef __STDC_CONSTANT_MACROS
#define __STDC_CONSTANT_MACROS
#endif
#ifndef __STDC_LIMIT_MACROS
#define __STDC_LIMIT_MACROS
#endif
#ifdef TARGET_POSIX
#include <stdint.h>
#endif

using namespace ffmpegdirect;

TimeshiftStream::TimeshiftStream(IManageDemuxPacket* demuxPacketManager,
                                 const Properties& props,
                                 const HttpProxy& httpProxy)
  : FFmpegStream(demuxPacketManager, props, httpProxy)
{
  std::random_device randomDevice; //Will be used to obtain a seed for the random number engine
  m_randomGenerator = std::mt19937(randomDevice()); //Standard mersenne_twister_engine seeded with randomDevice()
  m_randomDistribution = std::uniform_int_distribution<>(0, 1000);
}

TimeshiftStream::~TimeshiftStream()
{

}

bool TimeshiftStream::Open(const std::string& streamUrl, const std::string& mimeType, bool isRealTimeStream, const std::string& programProperty)
{
  if (FFmpegStream::Open(streamUrl, mimeType, isRealTimeStream, programProperty))
  {
    if (Start())
      return true;
    else
      Close();
  }

  return false;
}

DEMUX_PACKET* TimeshiftStream::DemuxRead()
{
  std::unique_lock<std::mutex> lock(m_mutex);
  m_condition.wait_for(lock, std::chrono::milliseconds(10), [&] { return m_timeshiftBuffer.HasPacketAvailable(); });

  return m_timeshiftBuffer.ReadPacket();
}

bool TimeshiftStream::Start()
{
  if (m_running)
    return true;

  if (m_timeshiftBuffer.Start(GenerateStreamId(m_streamUrl)))
  {
    Log(LOGLEVEL_DEBUG, "%s - Timeshift: started", __FUNCTION__);
    m_running = true;
    m_inputThread = std::thread([&] { DoReadWrite(); });

    return true;
  }

  Log(LOGLEVEL_DEBUG, "%s - Timeshift: failed to start", __FUNCTION__);
  return false;
}

void TimeshiftStream::Close()
{
  m_running = false;
  DemuxAbort();
  if (m_inputThread.joinable())
    m_inputThread.join();

  FFmpegStream::Close();

  Log(LOGLEVEL_DEBUG, "%s - Timeshift: closed", __FUNCTION__);
}

void TimeshiftStream::DoReadWrite()
{
  Log(LOGLEVEL_DEBUG, "%s - Timeshift: started", __FUNCTION__);

  // A live source that dies mid-stream leaves DemuxRead() returning nullptr immediately and for
  // ever. Spinning on that pegs a core for tens of minutes and, because the buffer never learns
  // the stream ended, Kodi's own end-of-stream path never runs. Track the idle time and declare
  // the stream finished instead.
  //
  // 30s is deliberately above TIMESHIFT_SEGMENT_LENGTH_SECS (12s) and above the largest gap
  // actually measured between segment rollovers on this provider (17.9s). That is real margin,
  // but it is not a guarantee - a provider with a longer quiet period than 30s would be cut off.
  constexpr auto SOURCE_IDLE_TIMEOUT = std::chrono::seconds(30);
  constexpr auto SOURCE_IDLE_BACKOFF = std::chrono::milliseconds(50);

  bool seenData = false;
  auto lastPacketTime = std::chrono::steady_clock::now();

  while (m_running)
  {
    DEMUX_PACKET* pPacket = FFmpegStream::DemuxRead();
    if (!pPacket && DemuxAborted())
    {
      // DemuxRead() also returns nullptr when we aborted the read ourselves, which happens on
      // seek, flush and stream close. That is not a dead source, so it must not age the idle
      // timer - otherwise a slow seek ends the stream.
      lastPacketTime = std::chrono::steady_clock::now();
    }

    if (pPacket)
    {
      // Zero-size packets (EAGAIN/bReturnEmpty at FFmpegStream.cpp:470-471,
      // STREAMCHANGE at FFmpegStream.cpp:379) carry no media and must NOT reset the
      // 30s idle timer. AddPacket() still must receive every non-null packet —
      // TimeshiftSegment::AddPacket (TimeshiftSegment.cpp:79) frees it, and
      // STREAMCHANGE must reach core via ReadPacket. Capture the payload flag BEFORE
      // AddPacket (it frees pPacket internally), then gate only the timer on it.
      const bool hasMedia = pPacket->iSize > 0;
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_timeshiftBuffer.AddPacket(pPacket);
      }
      seenData = true;
      if (hasMedia)
        lastPacketTime = std::chrono::steady_clock::now();
    }
    else if (seenData && std::chrono::steady_clock::now() - lastPacketTime >= SOURCE_IDLE_TIMEOUT)
    {
      Log(LOGLEVEL_WARNING,
          "%s - Source idle for %d seconds - attempting in-place recovery (buffer held, probe)",
          __FUNCTION__, static_cast<int>(SOURCE_IDLE_TIMEOUT.count()));
      if (!RecoverSource(/*maxAttempts=*/3, /*perAttemptMs=*/2000))
      {
        // Recovery exhausted: treat as a genuinely-dead source and fall back to the
        // existing end-of-stream path. This keeps core's pvr:// retry (VideoPlayer.cpp)
        // as the dead-source backstop - the old .seg cleanup + stream-id rotation
        // happen exactly as before for a real outage.
        Log(LOGLEVEL_ERROR,
            "%s - Source recovery failed - declaring end of stream", __FUNCTION__);
        m_timeshiftBuffer.Finish();
        m_condition.notify_all();
        m_running = false;
        break;
      }
      // Source recovered in place: m_finished stays false, so the timeshift buffer
      // keeps serving the user's current read position instead of tearing it down and
      // cutting to live. The probe packet was already re-injected inside RecoverSource;
      // restart the idle window from here.
      lastPacketTime = std::chrono::steady_clock::now();
    }
    else
    {
      // Do not spin: a dead source would otherwise burn a core at full tilt.
      std::this_thread::sleep_for(SOURCE_IDLE_BACKOFF);
      continue;
    }

    m_condition.notify_one();
  }
  Log(LOGLEVEL_DEBUG, "%s - Timeshift: stopped", __FUNCTION__);
  return;
}

bool TimeshiftStream::RecoverSource(int maxAttempts, int perAttemptMs)
{
  for (int attempt = 1; attempt <= maxAttempts && m_running; ++attempt)
  {
    Log(LOGLEVEL_DEBUG,
        "%s - Source idle - attempting in-place reconnect (attempt %d of %d, buffer retained)",
        __FUNCTION__, attempt, maxAttempts);

    // Light reconnect: flush ffmpeg's parser/decoder state WITHOUT tearing down
    // m_pFormatContext, m_streams or m_timeshiftBuffer. Re-connecting the curl handle is
    // intentionally NOT done here — m_curlInput is a base CurlInput (see the note below) and
    // CCurlFile's own auto-reconnect fires inside the probe. Dispose()/Open(false)/CreateStreams/Start
    // are deliberately skipped
    // - each one destroys state that a fresh re-open would land on live:
    //   - Dispose() frees m_ioContext / m_pFormatContext (FFmpegStream.cpp:658-661)
    //   - Open(false) -> CreateStreams reassigns every DemuxStream::uniqueId
    //     (FFmpegStream.cpp:2211), breaking core's cached stream routing
    //   - Start() mints a new TimeshiftBuffer (Segment ID: 0, new stream id) -> the jolt
    // Tell the timeshift buffer a recovery is in flight so ReadPacket() does not fabricate
    // successor .seg files at its live-edge branch while the writer is stalled.
    m_timeshiftBuffer.SetRecovering(true);
    Log(LOGLEVEL_DEBUG, "%s - SetRecovering(true): blocking TimeshiftBuffer.cpp:271 fabrication during probe",
        __FUNCTION__);

    // m_curlInput is a base CurlInput — TimeshiftStream uses the 3-arg FFmpegStream ctor
    // (TimeshiftStream.cpp:30 -> FFmpegStream.cpp:128-129), NOT CurlCatchupInput — so
    // Reset() dispatches to CurlInput::Reset(), a no-op (CurlInput.h:38). The byte-0
    // Close()+Open() lives only in CurlCatchupInput::Reset() (CurlCatchupInput.cpp:14-22),
    // reachable solely via FFmpegCatchupStream. kodi.log shows 0 "Closing and opening
    // stream" matches. m_filename was already set during Open() (FFmpegStream.cpp:177) and
    // stays valid. Recovery relies on CCurlFile's own auto-reconnect, which fires inside
    // FillBuffer during the probe below (CurlFile.cpp:1761-1887) and preserves m_filePos
    // (CurlFile.cpp:373-389) — no byte-0 re-read, so the stream id and uniqueId stay
    // untouched. Do NOT rebind m_curlInput to CurlCatchupInput: with seekable=0
    // (FFmpegStream.cpp:1014) Open() has no offset and would restart at byte 0, re-feeding
    // PAT/PMT/early PTS and re-running CreateStreams (FFmpegStream.cpp:2211) = the jolt.
    if (m_pFormatContext && m_pFormatContext->pb)
    {
      m_pFormatContext->pb->eof_reached = 0;
      avio_flush(m_pFormatContext->pb);
      avformat_flush(m_pFormatContext);
    }
    // Mirror FFmpegStream::DemuxFlush's packet reset (FFmpegStream.cpp:297-298) so the next
    // av_read_frame() fetches fresh data instead of replaying the stale EOF state.
    m_pkt.result = -1;
    av_packet_unref(&m_pkt.pkt);

    // NOTE: SetRecovering(false) is deliberately NOT set here. It is set on every exit
    // path inside the probe loop below, so fabrication stays blocked at
    // TimeshiftBuffer.cpp:271 through the whole 2s probe window.

    // Confirm the source is actually back by pulling a real packet within the window.
    // A genuine media packet carries payload (iSize > 0); EAGAIN/empty/STREAMCHANGE packets
    // come back zero-size, so they must not count as recovery - otherwise a permanently dead
    // source would retry forever and never reach the Finish() that core's pvr:// backstop
    // relies on. A real packet is re-injected so playback continues seamlessly; the main
    // DoReadWrite() loop then picks up the following packet on its next pass.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(perAttemptMs);
    while (std::chrono::steady_clock::now() < deadline && m_running)
    {
      if (DemuxAborted())
      {
        m_timeshiftBuffer.SetRecovering(false); // unblock ReadPacket:271 fabrication on abort
        return false; // external abort (seek/flush/close) - abort recovery, let DoReadWrite drop out
      }

      DEMUX_PACKET* probe = FFmpegStream::DemuxRead();
      Log(LOGLEVEL_DEBUG, "%s - probe attempt %d/%d, m_pkt.result=%d",
          __FUNCTION__, attempt, maxAttempts, m_pkt.result);
      if (!probe)
      {
        // nullptr distinguishes AVERROR_EOF (real end-of-stream, dvd_file_read
        // returning AVERROR_EOF at FFmpegStream.cpp:111) from -1 (transient curl
        // error e.g. HTTP 416 on reconnect: CurlFile.cpp:1850). m_pkt.result is
        // public (FFmpegStream.h:190); DemuxRead preserves AVERROR_EOF
        // (FFmpegStream.cpp:343) but DemuxFlush resets other negatives to -1
        // (FFmpegStream.cpp:297).
        if (m_pkt.result == AVERROR_EOF)
        {
          Log(LOGLEVEL_INFO, "%s - probe: AVERROR_EOF, source exhausted -> Finish()",
              __FUNCTION__);
          m_timeshiftBuffer.SetRecovering(false);
          return false;
        }
        // m_pkt.result == -1: transient (416/DNS/partial). Hold m_recovering so the
        // TimeshiftBuffer.cpp:271 fabrication gate stays closed while core CurlFile retries
        // the 416 range (EDIT 5-A); reuse the inter-attempt backoff below.
        Log(LOGLEVEL_WARNING, "%s - probe: transient %d (416/DNS/partial), retrying in-place",
            __FUNCTION__, m_pkt.result);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
      if (probe->iSize > 0)
      {
        {
          std::lock_guard<std::mutex> lock(m_mutex); // TimeshiftStream's own m_mutex (TimeshiftStream.h:58)
          m_timeshiftBuffer.AddPacket(probe);
        }
        m_timeshiftBuffer.SetRecovering(false); // confirmed live data; resume normal read path
        return true;
      }
      // Zero-size probe (EAGAIN/STREAMCHANGE): transient, keep polling. Free it — previously
      // leaked one DEMUX_PACKET per EAGAIN iteration (m_demuxPacketManager via BaseStream.h:63).
      m_demuxPacketManager->FreeDemuxPacketFromInputStreamAPI(probe);
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    // Probe window exhausted for THIS attempt: retry. Deliberately do NOT clear m_recovering
    // here — it must stay true across the for-loop boundary so ReadPacket() cannot fabricate a
    // successor .seg at TimeshiftBuffer.cpp:271 during the inter-attempt window while the writer
    // is stalled (the reader thread in TimeshiftStream::DemuxRead polls every 10ms and can reach
    // the live edge here). m_recovering is cleared only on terminal exits: nullptr/success/abort
    // (the returns above) or the final return below. See the invariant asserted in recovery-sim.cpp.
  }

  // All attempts exhausted: the source is dead. Clear m_recovering once, on the terminal exit,
  // so the buffer is neutral before Finish() tears the stream down.
  m_timeshiftBuffer.SetRecovering(false);
  return false;
}

void TimeshiftStream::GetCapabilities(kodi::addon::InputstreamCapabilities& caps)
{
  caps.SetMask(INPUTSTREAM_SUPPORTS_IDEMUX |
    INPUTSTREAM_SUPPORTS_ITIME |
    INPUTSTREAM_SUPPORTS_SEEK |
    INPUTSTREAM_SUPPORTS_PAUSE);
}

int64_t TimeshiftStream::LengthStream()
{
  int64_t length = -1;
  kodi::addon::InputstreamTimes times;
  if (GetTimes(times) && times.GetPtsEnd() >= times.GetPtsBegin())
    length = static_cast<int64_t>(times.GetPtsEnd() - times.GetPtsBegin());

  return length;
}

bool TimeshiftStream::GetTimes(kodi::addon::InputstreamTimes& times)
{
  times.SetStartTime(m_timeshiftBuffer.GetStartTimeSecs());
  times.SetPtsStart(0);
  times.SetPtsBegin(m_timeshiftBuffer.GetEarliestSegmentMillisecondsSinceStart() * 1000);
  times.SetPtsEnd(m_timeshiftBuffer.GetMillisecondsSinceStart() * 1000);

  return true;
}

bool TimeshiftStream::IsRealTimeStream()
{
  return true;
}

bool TimeshiftStream::DemuxSeekTime(double timeMs, bool backwards, double& startpts)
{
  return m_timeshiftBuffer.Seek(timeMs);
}

void TimeshiftStream::DemuxSetSpeed(int speed)
{
  Log(LOGLEVEL_DEBUG, "%s - DemuxSetSpeed %d", __FUNCTION__, speed);

  if (m_demuxSpeed == STREAM_PLAYSPEED_PAUSE && speed != STREAM_PLAYSPEED_PAUSE)
    m_timeshiftBuffer.SetPaused(false); // Resume Playback
  else if (m_demuxSpeed != STREAM_PLAYSPEED_PAUSE && speed == STREAM_PLAYSPEED_PAUSE)
    m_timeshiftBuffer.SetPaused(true); // Pause Playback

  m_demuxSpeed = speed;
}

std::string TimeshiftStream::GenerateStreamId(const std::string streamUrl)
{
  std::string sourceString;
  sourceString.append(streamUrl);

  sourceString += "-" + std::to_string(m_randomDistribution(m_randomGenerator));

  const char* calcString = sourceString.c_str();
  int iId = 0;
  int c;
  while ((c = *calcString++))
    iId = ((iId << 5) + iId) + c; /* iId * 33 + c */

  return std::to_string(abs(iId));
}
