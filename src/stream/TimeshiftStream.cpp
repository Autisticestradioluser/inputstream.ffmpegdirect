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
  , m_terminalEof(props.m_terminalEof)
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
  m_condition.wait_for(lock, std::chrono::milliseconds(10), [&] { return !m_running || m_timeshiftBuffer.HasPacketAvailable(); });

  DEMUX_PACKET* packet = m_timeshiftBuffer.ReadPacket();
  // An empty packet is EOF only if the source ended and the reader has caught
  // up; disk segments still pending or failed to load also read empty.
  if (m_sourceEnded && packet && packet->iSize == 0 && m_timeshiftBuffer.ReadAllWrittenPackets())
  {
    m_demuxPacketManager->FreeDemuxPacketFromInputStreamAPI(packet);
    return nullptr;
  }
  return packet;
}

bool TimeshiftStream::Start()
{
  if (m_running)
    return true;

  if (m_timeshiftBuffer.Start(GenerateStreamId(m_streamUrl)))
  {
    Log(LOGLEVEL_DEBUG, "%s - Timeshift: started", __FUNCTION__);
    m_sourceEnded = false;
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
      if (!RecoverSource())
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
    else if (m_lastPacketResult == AVERROR_EOF)
    {
      // FFmpeg itself reported end of stream. Skip the idle timeout and attempt
      // recovery straight away: a live HLS reload can hit FFmpeg's retry limit
      // without the source ending (upstream's non-terminal case), and only
      // RecoverSource can tell a recoverable stall from a genuinely dead source.
      // When recovery exhausts, Finish() declares end of stream - our unconditional
      // termination, which is why the opt-in terminal_eof short-circuit is not
      // taken here.
      if (!RecoverSource())
      {
        Log(LOGLEVEL_ERROR,
            "%s - Source recovery failed - declaring end of stream", __FUNCTION__);
        m_timeshiftBuffer.Finish();
        m_condition.notify_all();
        m_running = false;
        break;
      }
      // Source recovered in place: restart the idle window from here.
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

bool TimeshiftStream::RecoverSource()
{
  using Clock = std::chrono::steady_clock;
  const int64_t kBudgetMs = 120000;          // R1: wall-clock budget of one recovery
  const int64_t kPauseExtensionMs = 3600000; // R7: while paused, keep going this long in total
  const int64_t kBackoffFirstMs = 2000;       // R2: first wait after a rejected attempt
  const int64_t kBackoffCapMs = 10000;        // R2: the wait doubles up to this
  const int64_t kStopCheckMs = 100;           // R2: re-test the stop flag at least this often
  const int64_t kProbeWindowMs = 2000;        // EDIT 7: how long one attempt waits for a packet
  const int64_t kProbeStepMs = 50;            // EDIT 7: sleep between reads inside the window

  const Clock::time_point start = Clock::now();
  int64_t deadlineMs = kBudgetMs; // counted from start; R7 may move it
  int64_t backoffMs = kBackoffFirstMs;
  int attempts = 0;
  int rejected = 0;
  bool recovered = false;
  bool stopped = false;

  m_timeshiftBuffer.SetRecovering(true); // R3: true from here until this function returns
  Log(LOGLEVEL_DEBUG, "%s - SetRecovering(true): blocking TimeshiftBuffer.cpp:271 fabrication during probe", __FUNCTION__);

  while (!recovered && !stopped)
  {
    if (!m_running) // R11: stream is being closed
    {
      stopped = true;
      break;
    }

    attempts++;
    int64_t usedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    Log(LOGLEVEL_DEBUG, "%s - Source idle - attempting in-place reconnect (attempt %d, %lld ms of %lld ms budget used)", __FUNCTION__, attempts, static_cast<long long>(usedMs), static_cast<long long>(kBudgetMs));

    // Light reconnect: flush ffmpeg's parser/decoder state WITHOUT tearing down
    // m_pFormatContext, m_streams or m_timeshiftBuffer. Same calls in the same order as EDIT 7:
    // Reset() + avio_flush + avformat_flush + m_pkt reset. No Dispose()/Open()/Start() --
    // each destroys live state: Dispose() frees m_pFormatContext (FFmpegStream.cpp:658-661),
    // Open() reassigns uniqueIds (FFmpegStream.cpp:2211), Start() mints a new TimeshiftBuffer.
    m_curlInput->Reset();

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

    // Confirm the source is actually back by pulling a real packet within the window.
    // A genuine media packet carries payload (iSize > 0); EAGAIN/empty/STREAMCHANGE packets
    // come back zero-size, so they must not count as recovery - otherwise a permanently dead
    // source would retry forever and never reach the Finish() that core's pvr:// backstop
    // relies on. A real packet is re-injected so playback continues seamlessly; the main
    // DoReadWrite() loop then picks up the following packet on its next pass.
    for (int64_t waited = 0; waited < kProbeWindowMs; waited += kProbeStepMs)
    {
      if (!m_running) // R11: stream is being closed during probe
      {
        stopped = true;
        break;
      }
      if (DemuxAborted())
      {
        m_timeshiftBuffer.SetRecovering(false);
        return false; // external abort (seek/flush) - abort recovery, let DoReadWrite drop out
      }

      DEMUX_PACKET* probe = FFmpegStream::DemuxRead();
      Log(LOGLEVEL_DEBUG, "%s - probe attempt %d, m_pkt.result=%d", __FUNCTION__, attempts, m_pkt.result); // R12
      if (!probe)
      {
        // nullptr distinguishes AVERROR_EOF from -1. After Reset() re-established
        // the connection (above), AVERROR_EOF means the next segment isn't available
        // yet (server-side rotation) -- transient, not terminal. -1 means a
        // connection-level error (DNS/timeout/416). Both retry within the window.
        // m_pkt.result is public (FFmpegStream.h:193); DemuxRead preserves AVERROR_EOF
        // (FFmpegStream.cpp:343) and DemuxFlush resets other negatives to -1 (FFmpegStream.cpp:297).
        if (m_pkt.result == AVERROR_EOF)
        {
          Log(LOGLEVEL_DEBUG, "%s - probe: AVERROR_EOF, retrying in-place (next segment pending?)", __FUNCTION__);
        }
        else
        {
          Log(LOGLEVEL_WARNING, "%s - probe: transient %d, retrying in-place", __FUNCTION__, m_pkt.result);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kProbeStepMs));
        continue;
      }
      if (probe->iSize > 0)
      {
        {
          std::lock_guard<std::mutex> lock(m_mutex); // TimeshiftStream's own m_mutex (TimeshiftStream.h:59)
          m_timeshiftBuffer.AddPacket(probe);
        }
        recovered = true;
        break;
      }
      // Zero-size probe (EAGAIN/STREAMCHANGE): transient, keep polling. Free it -- previously
      // leaked one DEMUX_PACKET per EAGAIN iteration (m_demuxPacketManager via BaseStream.h:63).
      m_demuxPacketManager->FreeDemuxPacketFromInputStreamAPI(probe);
      std::this_thread::sleep_for(std::chrono::milliseconds(kProbeStepMs));
    }
    if (recovered || stopped)
      break;

    // No media packet within the probe window: the attempt is rejected (R4).
    rejected++;
    usedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    if (usedMs >= deadlineMs)
    {
      if (m_playbackPaused.load() && usedMs < kPauseExtensionMs)
        deadlineMs = usedMs + kBudgetMs; // R7: paused, so the buffer is not being watched
      else
        break; // R6: give up (logged below)
    }
    // R2: never sleep past the deadline. Backoff sleeps do not advance the budget.
    int64_t waitMs = backoffMs;
    int64_t remaining = deadlineMs - usedMs;
    if (waitMs > remaining)
      waitMs = remaining;
    Log(LOGLEVEL_INFO, "%s - reconnect rejected (attempt %d), backing off %lld ms (%lld ms of %lld ms budget used)", __FUNCTION__, attempts, static_cast<long long>(waitMs), static_cast<long long>(usedMs), static_cast<long long>(kBudgetMs));
    for (int64_t left = waitMs; left > 0; )
    {
      if (!m_running) // R11: stream is being closed during backoff
      {
        stopped = true;
        break;
      }
      const int64_t slice = left < kStopCheckMs ? left : kStopCheckMs;
      std::this_thread::sleep_for(std::chrono::milliseconds(slice));
      left -= slice;
    }
    // R2: double the backoff, capped.
    backoffMs = backoffMs * 2;
    if (backoffMs > kBackoffCapMs)
      backoffMs = kBackoffCapMs;
  }

  const int64_t totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
  m_timeshiftBuffer.SetRecovering(false); // R3: every terminal exit that reaches here passes through once
  if (recovered)
  {
    Log(LOGLEVEL_INFO, "%s - recovered after %d attempt(s) in %lld ms (%d rejected)", __FUNCTION__, attempts, static_cast<long long>(totalMs), rejected);
    return true;
  }
  if (stopped)
  {
    Log(LOGLEVEL_INFO, "%s - stopped after %d attempt(s) in %lld ms (stream closing)", __FUNCTION__, attempts, static_cast<long long>(totalMs));
    return false;
  }
  Log(LOGLEVEL_WARNING, "%s - giving up after %d attempt(s) in %lld ms (budget %lld ms, paused=%d)", __FUNCTION__, attempts, static_cast<long long>(totalMs), static_cast<long long>(kBudgetMs), m_playbackPaused.load() ? 1 : 0);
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
  // A finite source is read faster than it plays, so the buffered endpoint can
  // sit ahead of wall time; after the source ends it stops moving.
  int64_t endMilliseconds = m_timeshiftBuffer.GetBufferedMillisecondsSinceStart();
  if (!m_sourceEnded)
  {
    const int64_t wallMilliseconds = m_timeshiftBuffer.GetMillisecondsSinceStart();
    if (wallMilliseconds > endMilliseconds)
      endMilliseconds = wallMilliseconds;
  }

  times.SetStartTime(m_timeshiftBuffer.GetStartTimeSecs());
  times.SetPtsStart(0);
  times.SetPtsBegin(m_timeshiftBuffer.GetEarliestSegmentMillisecondsSinceStart() * 1000);
  times.SetPtsEnd(endMilliseconds * 1000);

  return true;
}

bool TimeshiftStream::IsRealTimeStream()
{
  return m_isRealTimeStream;
}

bool TimeshiftStream::DemuxSeekTime(double timeMs, bool backwards, double& startpts)
{
  return m_timeshiftBuffer.Seek(timeMs);
}

void TimeshiftStream::DemuxSetSpeed(int speed)
{
  Log(LOGLEVEL_DEBUG, "%s - DemuxSetSpeed %d", __FUNCTION__, speed);

  const bool willPause = (speed == STREAM_PLAYSPEED_PAUSE);
  if (m_demuxSpeed == STREAM_PLAYSPEED_PAUSE && speed != STREAM_PLAYSPEED_PAUSE)
    m_timeshiftBuffer.SetPaused(false); // Resume Playback
  else if (m_demuxSpeed != STREAM_PLAYSPEED_PAUSE && speed == STREAM_PLAYSPEED_PAUSE)
    m_timeshiftBuffer.SetPaused(true); // Pause Playback

  m_playbackPaused.store(willPause);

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
