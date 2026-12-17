/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "TimeshiftBuffer.h"

#include "url/URL.h"
#include "../utils/DiskUtils.h"
#include "../utils/Log.h"

#include <kodi/tools/StringUtils.h>
#include <kodi/Filesystem.h>

using namespace ffmpegdirect;
using namespace kodi::tools;

TimeshiftBuffer::TimeshiftBuffer(IManageDemuxPacket* demuxPacketManager)
  : m_demuxPacketManager(demuxPacketManager)
{
  m_timeshiftBufferPath = kodi::addon::GetSettingString("timeshiftBufferPath");
  if (m_timeshiftBufferPath.empty())
  {
    m_timeshiftBufferPath = DEFAULT_TIMESHIFT_BUFFER_PATH;
  }
  else
  {
    if (StringUtils::EndsWith(m_timeshiftBufferPath, "/") || StringUtils::EndsWith(m_timeshiftBufferPath, "\\"))
      m_timeshiftBufferPath.pop_back();
  }

  if (!kodi::vfs::DirectoryExists(m_timeshiftBufferPath))
    kodi::vfs::CreateDirectory(m_timeshiftBufferPath);

  if (!kodi::addon::CheckSettingBoolean("timeshiftEnableLimit", m_enableOnDiskSegmentLimit))
    m_enableOnDiskSegmentLimit = true;
  float onDiskTotalLengthHours = kodi::addon::GetSettingFloat("timeshiftOnDiskLength");
  if (onDiskTotalLengthHours <= 0.0f)
    onDiskTotalLengthHours = DEFAULT_TIMESHIFT_SEGMENT_ON_DISK_LENGTH_HOURS;
  int onDiskTotalLengthSeconds = onDiskTotalLengthHours * 60 * 60;

  if (m_enableOnDiskSegmentLimit)
    Log(LOGLEVEL_INFO, "%s - On disk length limit 'enabled', length limit set to %.2f hours", __FUNCTION__, onDiskTotalLengthHours);
  else
    Log(LOGLEVEL_INFO, "%s - On disk length limit 'disabled'", __FUNCTION__);

  m_maxOnDiskSegments = (onDiskTotalLengthSeconds / TIMESHIFT_SEGMENT_LENGTH_SECS) + 1;
}

TimeshiftBuffer::~TimeshiftBuffer()
{
  if (!m_streamId.empty())
  {
    //We need to make sure any filehandle is closed as you can't delete an open file on windows
    m_writeSegment->MarkAsComplete();
    for (int segmentId = m_earliestOnDiskSegmentId; segmentId <= m_writeSegment->GetSegmentId(); segmentId++)
    {
      std::string segmentFilename = StringUtils::Format("%s-%08d.seg", m_streamId.c_str(), segmentId);
      Log(LOGLEVEL_DEBUG, "%s - Deleting on disk segment - Segment ID: %d, Segment Filename: %s", __FUNCTION__, segmentId, segmentFilename.c_str());

      kodi::vfs::DeleteFile(m_timeshiftBufferPath + "/" + segmentFilename);
    }
  }

  m_segmentIndexFileHandle.Close();
  kodi::vfs::DeleteFile(m_segmentIndexFilePath);
}

bool TimeshiftBuffer::Start(const std::string& streamId)
{
  // Start() truncates and reopens the .idx file below, so the segment counters must restart at
  // zero with it. SearchOnDiskIndex() assumes line N describes segment N (it offsets by
  // searchValue * SEGMENT_INDEX_FILE_LINE_LENGTH), so leaving a stale m_currentSegmentIndex
  // would make every lookup after a restart land on the wrong line.
  m_finished = false;
  m_recovering = false;
  m_currentSegmentIndex = 0;
  m_segmentTotalCount = 0;
  m_earliestOnDiskSegmentId = 0;
  m_lastSegmentSecondsSinceStart = 0;
  m_lastPacketSecondsSinceStart = 0;
  m_segmentTimeIndexMap.clear();
  m_segmentIndexFilePath = m_timeshiftBufferPath + "/" + streamId + ".idx";
  // We need to pass the overwrite parameter as true as otherwise
  // opening on SMB for write on android will fail.
  if (!m_segmentIndexFileHandle.OpenFileForWrite(m_segmentIndexFilePath, true))
  {
    uint64_t freeSpaceMB = 0;
    if (DiskUtils::GetFreeDiskSpaceMB(m_timeshiftBufferPath, freeSpaceMB))
      Log(LOGLEVEL_ERROR, "%s - Failed to open segment index file on disk: %s, disk free space (MB): %lld", __FUNCTION__, CURL::GetRedacted(m_segmentIndexFilePath).c_str(), static_cast<long long>(freeSpaceMB));
    else
      Log(LOGLEVEL_ERROR, "%s - Failed to open segment index file on disk: %s, not possible to calculate free space", __FUNCTION__, CURL::GetRedacted(m_segmentIndexFilePath).c_str());
    return false;
  }

  m_streamId = streamId;

  m_startedTimePoint = std::chrono::high_resolution_clock::now();
  m_startTime = std::time(nullptr);

  m_firstSegment = std::make_shared<TimeshiftSegment>(m_demuxPacketManager, m_streamId, m_currentSegmentIndex, m_timeshiftBufferPath);
  m_writeSegment = m_firstSegment;
  m_segmentTimeIndexMap[0] = m_writeSegment;
  m_currentSegmentIndex++;
  m_segmentTotalCount++;
  m_readSegment = m_writeSegment;

  return true;
}

void TimeshiftBuffer::AddPacket(DEMUX_PACKET* packet)
{
  std::lock_guard<std::mutex> lock(m_mutex);

  // The source has been declared finished. Accepting a further packet would roll the write
  // segment over and emit a second index line for a segment Finish() already closed.
  if (m_finished)
  {
    // Return the packet to Kodi rather than dropping it - the early return above would
    // otherwise leak the caller's allocation.
    m_demuxPacketManager->FreeDemuxPacketFromInputStreamAPI(packet);
    return;
  }

  if (packet->pts != STREAM_NOPTS_VALUE)
  {
    const int64_t packetMilliseconds = static_cast<int64_t>(packet->pts / STREAM_TIME_BASE * 1000);
    if (packetMilliseconds > m_lastPacketMilliseconds)
      m_lastPacketMilliseconds = packetMilliseconds;
  }

  // Useful for debugging the initial set of packets in a stream
  if (m_readingInitialPackets)
  {
    Log(LOGLEVEL_DEBUG, "%s - Writing first segment - PTS: %f, DTA: %f, pts sec: %f, dts sec: %f", __FUNCTION__, packet->pts, packet->dts, packet->pts / STREAM_TIME_BASE, packet->dts / STREAM_TIME_BASE);

    // Note that this is a heuristic for a packet stream stabilising, unknown if it's true of all stream types
    if (packet->pts != STREAM_NOPTS_VALUE && packet->pts == packet->dts)
      m_readingInitialPackets = false;
  }

  const bool havePts = packet->pts != STREAM_NOPTS_VALUE && packet->pts > 0;
  int secondsSinceStart = 0;
  if (havePts)
    secondsSinceStart = packet->pts / STREAM_TIME_BASE;

  // A splice that rebases PTS shows up as a jump between consecutive
  // packets far above the largest healthy gap. Log it once at the boundary so
  // kodi.log can be correlated with VideoPlayer's catch-up seek storm that
  // follows; nothing is rebased here yet.
  //
  // Only packets with a valid PTS take part: zero-size EAGAIN/timeout and
  // STREAMCHANGE packets carry STREAM_NOPTS_VALUE and must neither trigger the
  // check nor reset the baseline — Finish() writes this baseline + 1 as the
  // end time of the final .idx line, so a NOPTS reset would corrupt it.
  if (havePts)
  {
    const int ptsDelta = secondsSinceStart - m_lastPacketSecondsSinceStart;
    if (m_lastPacketSecondsSinceStart > 0 &&
        (ptsDelta > PTS_SPLICE_LOG_THRESHOLD_SECS || ptsDelta < -PTS_SPLICE_LOG_THRESHOLD_SECS))
      Log(LOGLEVEL_WARNING, "%s - PTS discontinuity: last packet %ds, this packet %ds (delta %ds)",
          __FUNCTION__, m_lastPacketSecondsSinceStart, secondsSinceStart, ptsDelta);
  }

  if (secondsSinceStart - m_lastSegmentSecondsSinceStart >= TIMESHIFT_SEGMENT_LENGTH_SECS)
  {
    m_readingInitialPackets = false;

    if (secondsSinceStart != m_lastPacketSecondsSinceStart)
    {
      m_readingInitialPackets = false;

      std::shared_ptr<TimeshiftSegment> m_previousWriteSegment = m_writeSegment;
      m_previousWriteSegment->MarkAsComplete();

      Log(LOGLEVEL_DEBUG, "%s - Writing new segment - seconds: %d, last seg seconds: %d, last seg packet count: %d, new seg index: %d, pts %.2f, dts: %.2f, pts sec: %.0f, dts sec: %.0f",
                         __FUNCTION__, secondsSinceStart, m_lastSegmentSecondsSinceStart, m_previousWriteSegment->GetPacketCount(), m_currentSegmentIndex,
                         packet->pts, packet->dts, packet->pts / STREAM_TIME_BASE, packet->dts / STREAM_TIME_BASE);

      if (m_segmentIndexFileHandle.IsOpen())
      {
        std::string line = StringUtils::Format("%9d,%9d,%9d\n", m_previousWriteSegment->GetSegmentId(), m_lastSegmentSecondsSinceStart, secondsSinceStart); // 30 characters per line
        m_segmentIndexFileHandle.Write(line.c_str(), line.length());
      }

      if (m_segmentTimeIndexMap.size() > MAX_IN_MEMORY_SEGMENT_INDEXES)
        RemoveOldestInMemoryAndOnDiskSegments();

      m_writeSegment = std::make_shared<TimeshiftSegment>(m_demuxPacketManager, m_streamId, m_currentSegmentIndex, m_timeshiftBufferPath);
      m_previousWriteSegment->SetNextSegment(m_writeSegment);
      m_segmentTimeIndexMap[secondsSinceStart] = m_writeSegment;
      m_currentSegmentIndex++;
      m_segmentTotalCount++;
      m_lastSegmentSecondsSinceStart = secondsSinceStart;
    }
  }
  // Same valid-PTS guard as the discontinuity check: the baseline tracks the
  // last real media packet, so NOPTS packets cannot zero it (Finish() reads it).
  if (havePts)
    m_lastPacketSecondsSinceStart = secondsSinceStart;

  m_writeSegment->AddPacket(packet);
}

void TimeshiftBuffer::RemoveOldestInMemoryAndOnDiskSegments()
{
  std::shared_ptr<TimeshiftSegment> oldFirstSegment = m_firstSegment;

  m_firstSegment = oldFirstSegment->GetNextSegment();
  oldFirstSegment->SetNextSegment(nullptr);
  int timeToRemove = m_segmentTimeIndexMap.cbegin()->first;
  m_segmentTimeIndexMap.erase(timeToRemove);
  m_minInMemorySeekTimeIndex = m_segmentTimeIndexMap.cbegin()->first;

  Log(LOGLEVEL_DEBUG, "%s - Removed oldest in memory segment with ID: %d", __FUNCTION__, oldFirstSegment->GetSegmentId());

  // Eviction only removes segments the reader has fully passed — never the segment
  // containing the reader's current position. The +TIMESHIFT_SEGMENT_LENGTH_SECS
  // margin ensures m_currentDemuxTimeIndex is at least one full segment ahead
  // before we evict the segment that m_minOnDiskSeekTimeIndex points at. Without
  // this, a stale m_currentDemuxTimeIndex (frozen during a long pause) can evict
  // the exact segment the reader is sitting in, then a catch-up seek to a PTS
  // inside that segment fails because the .seg file was deleted.
  if (m_enableOnDiskSegmentLimit && !m_paused &&
      m_segmentTotalCount > m_maxOnDiskSegments &&
      m_currentDemuxTimeIndex >= m_minOnDiskSeekTimeIndex + TIMESHIFT_SEGMENT_LENGTH_SECS)
  {
    while (m_segmentTotalCount > m_maxOnDiskSegments &&
           m_currentDemuxTimeIndex >= m_minOnDiskSeekTimeIndex + TIMESHIFT_SEGMENT_LENGTH_SECS)
    {
      std::string segmentFilename = StringUtils::Format("%s-%08d.seg", m_streamId.c_str(), m_earliestOnDiskSegmentId);
      if (kodi::vfs::FileExists(m_timeshiftBufferPath + "/" + segmentFilename))
      {
        kodi::vfs::DeleteFile(m_timeshiftBufferPath + "/" + segmentFilename);
        Log(LOGLEVEL_DEBUG, "%s - Removed oldest on disk segment with ID: %d - currentDemuxTimeSeconds: %d, min on disk time: %d", __FUNCTION__, m_earliestOnDiskSegmentId, m_currentDemuxTimeIndex, m_minOnDiskSeekTimeIndex);
      }
      else
      {
        Log(LOGLEVEL_DEBUG, "%s - On disk segment ID: %d already gone (stale .idx entry)", __FUNCTION__, m_earliestOnDiskSegmentId);
      }
      m_earliestOnDiskSegmentId++;
      m_segmentTotalCount--;

      SegmentIndexOnDiskEntry indexEntry = SearchOnDiskIndex(SegmentIndexSearchBy::SEGMENT_ID, m_earliestOnDiskSegmentId);

      if (indexEntry.m_segmentId >= 0)
        m_minOnDiskSeekTimeIndex = indexEntry.m_timeIndexStart;
    }
  }
}

void TimeshiftBuffer::Finish()
{
  std::lock_guard<std::mutex> lock(m_mutex);

  if (m_finished)
    return;

  m_finished = true;

  // Close out the segment currently being written so it can still be read back from disk.
  if (!m_writeSegment || m_writeSegment->GetPacketCount() == 0)
    return;

  m_writeSegment->MarkAsComplete();

  if (m_segmentIndexFileHandle.IsOpen())
  {
    // Must stay byte-identical in FORMAT to the per-segment write above: SearchOnDiskIndex()
    // derives the on-disk offset as (searchValue * SEGMENT_INDEX_FILE_LINE_LENGTH), so a
    // different width silently corrupts every index lookup after this point.
    // The end value is EXCLUSIVE, as in the rollover write, where it is the first second of the
    // NEXT segment. SearchOnDiskIndex() tests searchValue < timeIndexEnd, so writing the last
    // packet's own second here would make that second unreachable by a time seek.
    std::string line = StringUtils::Format("%9d,%9d,%9d\n", m_writeSegment->GetSegmentId(),
                                           m_lastSegmentSecondsSinceStart,
                                           m_lastPacketSecondsSinceStart + 1);
    m_segmentIndexFileHandle.Write(line.c_str(), line.length());
  }

  Log(LOGLEVEL_DEBUG, "%s - Source finished, closed segment id: %d, last packet seconds: %d",
      __FUNCTION__, m_writeSegment->GetSegmentId(), m_lastPacketSecondsSinceStart);
}

DEMUX_PACKET* TimeshiftBuffer::ReadPacket()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  DEMUX_PACKET* packet = nullptr;

  if (m_readSegment)
  {
    m_readSegment->LoadSegment();

    // Read here only on the normal path. Once the source is finished the drain block below does
    // the reading, and reading here as well would overwrite (and leak) the packet it returns.
    if (!m_finished)
      packet = m_readSegment->ReadPacket();

    if (!m_readSegment->HasPacketAvailable() && m_readSegment->ReadAllPackets())
    {
      std::shared_ptr<TimeshiftSegment> m_previousReadSegment = m_readSegment;

      m_readSegment = m_readSegment->GetNextSegment();
      // The write segment is incomplete on disk, so it can only be read from memory
      if (!m_readSegment && m_previousReadSegment->GetSegmentId() + 1 == m_writeSegment->GetSegmentId())
        m_readSegment = m_writeSegment;
      // Fabricating a successor on disk is only correct while the writer is still producing:
      // after the source is finished there is provably no successor, and making one here
      // creates one file per call forever.
      if (!m_readSegment && !m_finished && !m_recovering)
      {
        m_readSegment = std::make_shared<TimeshiftSegment>(m_demuxPacketManager, m_streamId, m_previousReadSegment->GetSegmentId() + 1, m_timeshiftBufferPath);
        m_readSegment->ForceLoadSegment();
      }

      if (m_readSegment)
      {
        m_readSegment->ResetReadIndex();
        m_previousReadSegment->ClearPackets();
        Log(LOGLEVEL_DEBUG, "%s - Reading next segment with id: %d, packet count: %d", __FUNCTION__, m_readSegment->GetSegmentId(), m_readSegment->GetPacketCount());
      }
    }

    // Once the source has been declared finished, keep serving whatever is still buffered and
    // report the end of the stream only once the buffer is genuinely drained.
    //
    // A zero-size packet is NOT a reliable "exhausted" signal here. TimeshiftSegment::ReadPacket()
    // returns an allocated zero-size packet when a segment is empty, but zero-size packets are also
    // stored legitimately - FFmpegStream::DemuxRead() produces them on the EAGAIN/timeout and
    // STREAMCHANGE paths, and DoReadWrite() feeds every non-null packet to AddPacket(). So decide
    // from what the SEGMENT still holds, and hand back whatever it has, empty or not.
    if (m_finished)
    {
      // Walk ONLY the real in-memory chain. Once the writer has stopped there is nothing beyond
      // the last segment it actually produced.
      //
      // Do NOT fabricate a successor here. The TimeshiftSegment constructor creates the .seg
      // file if it is missing, and ForceLoadSegment/LoadSegment then marks that empty segment
      // m_completed unconditionally - so the drain condition below is immediately true again
      // and the loop never terminates, creating a file per iteration until storage is full.
      while (m_readSegment && !m_readSegment->HasPacketAvailable() && m_readSegment->ReadAllPackets())
      {
        std::shared_ptr<TimeshiftSegment> nextSegment = m_readSegment->GetNextSegment();
        if (!nextSegment)
          break;

        m_readSegment = nextSegment;
        m_readSegment->ResetReadIndex();
      }

      if (!m_readSegment || !m_readSegment->HasPacketAvailable())
      {
        Log(LOGLEVEL_DEBUG, "%s - Reached end of stream", __FUNCTION__);
        return nullptr;
      }

      packet = m_readSegment->ReadPacket();
    }

    if (packet && packet->pts != STREAM_NOPTS_VALUE && packet->pts > 0)
      m_currentDemuxTimeIndex = packet->pts / STREAM_TIME_BASE;
  }
  else
  {
    // m_readSegment is null. On a finished buffer that means the drain above has consumed every
    // segment, so there is genuinely nothing left to hand back. Returning a zero-size packet here
    // is what core reads as "still working, ask me again": CVideoPlayer::Process()
    // (VideoPlayer.cpp:1722-1731) frees it, sleeps 10ms and loops, so the end of stream is never
    // signalled and the player spins on a frozen frame until the user cancels.
    //
    // The drain path returns nullptr exactly once and leaves m_readSegment null behind it, so
    // without this every subsequent call fell through to the packet below. That is why a clean
    // end-of-stream still failed to stop playback.
    //
    // Guarding on m_finished is sufficient and self-resetting: Start() clears it, so a restarted
    // buffer goes back to returning the zero-size "nothing yet" packet, which is what the live
    // path needs.
    if (m_finished)
      return nullptr;

    packet = m_demuxPacketManager->AllocateDemuxPacketFromInputStreamAPI(0);
  }

  return packet;
}

bool TimeshiftBuffer::Seek(double timeMs)
{
  int seekSeconds = timeMs / 1000;
  std::lock_guard<std::mutex> lock(m_mutex);

  Log(LOGLEVEL_DEBUG, "%s - Seek to %.0f ms -> %ds (on-disk from %ds, in-memory from %ds)",
      __FUNCTION__, timeMs, seekSeconds, m_minOnDiskSeekTimeIndex, m_minInMemorySeekTimeIndex);

  if (seekSeconds < 0)
      seekSeconds = m_minOnDiskSeekTimeIndex;

  // The target time is before the earliest on-disk segment: the .seg file was
  // deleted and the .idx entry is stale. Clamping to the earliest time still on
  // disk keeps the seek usable. Returning false here made core re-seek/loop and
  // could strand playback on an earlier region. The clamp still
  // refuses stale .idx lookups, it just never strands the player.
  if (seekSeconds < m_minOnDiskSeekTimeIndex)
  {
    Log(LOGLEVEL_WARNING, "%s - Seek target %ds is before earliest on-disk segment %ds, clamping to it",
        __FUNCTION__, seekSeconds, m_minOnDiskSeekTimeIndex);
    seekSeconds = m_minOnDiskSeekTimeIndex;
  }

  if (seekSeconds >= m_minInMemorySeekTimeIndex)
  {
    auto seekSegmentIndex = m_segmentTimeIndexMap.upper_bound(seekSeconds);
    // Upper bound gets the segment after the one we want
    if (seekSegmentIndex != m_segmentTimeIndexMap.begin())
      --seekSegmentIndex;

    if (seekSegmentIndex != m_segmentTimeIndexMap.end())
      m_readSegment = seekSegmentIndex->second;
    else // Jump to live segment
      m_readSegment = m_segmentTimeIndexMap.rbegin()->second;

    Log(LOGLEVEL_DEBUG, "%s - Buffer - SegmentID: %d, SeekSeconds: %d", __FUNCTION__, m_readSegment->GetSegmentId(), seekSeconds);

    m_readSegment->LoadSegment();
    if (m_readSegment->Seek(timeMs))
    {
      // Update the reader position so eviction logic tracks the actual seek target,
      // not the stale pre-seek PTS. Without this, eviction could remove segments
      // behind the new read position after a backward seek.
      m_currentDemuxTimeIndex = seekSeconds;
      return true;
    }
  }
  else // We need to find the segment in the index file as it's not in memory
  {
    SegmentIndexOnDiskEntry indexEntry = SearchOnDiskIndex(SegmentIndexSearchBy::TIME_INDEX, seekSeconds);

    if (indexEntry.m_segmentId >= 0)
    {
      std::string segmentFilename = StringUtils::Format("%s-%08d.seg", m_streamId.c_str(), indexEntry.m_segmentId);

      if (kodi::vfs::FileExists(m_timeshiftBufferPath + "/" + segmentFilename))
      {
        m_readSegment = std::make_shared<TimeshiftSegment>(m_demuxPacketManager, m_streamId, indexEntry.m_segmentId, m_timeshiftBufferPath);
        m_readSegment->ForceLoadSegment();
        // Same m_currentDemuxTimeIndex update as the in-memory path, for correctness
        // after backward seeks that land on disk.
        m_currentDemuxTimeIndex = seekSeconds;
        return true;
      }
    }
  }

  return false;
}

void TimeshiftBuffer::SetPaused(bool paused)
{
  std::lock_guard<std::mutex> lock(m_mutex);

  if (paused)
  {
    // If the read segment is not in memory clear it's next pointer so stays only on disk
    // Otherwise the the shared pointer will stay referenced.
    // Both pointers can be null: after the stream ends and the buffer drains, m_readSegment
    // is left null because we deliberately stop fabricating a successor.
    if (m_readSegment && m_firstSegment &&
        m_readSegment->GetSegmentId() < m_firstSegment->GetSegmentId())
      m_readSegment->SetNextSegment(nullptr);
  }

  Log(LOGLEVEL_INFO, "%s - Stream %s - time seconds: %d", __FUNCTION__, paused ? "paused" : "resumed", m_currentDemuxTimeIndex);

  m_paused = paused;
}

SegmentIndexOnDiskEntry TimeshiftBuffer::SearchOnDiskIndex(const SegmentIndexSearchBy& segmentIndexSearchBy, int searchValue)
{
  SegmentIndexOnDiskEntry entry;

  int seekStart = 0;
  // Here we calculate an exact byte offset for segment id search
  // and a lower-bound byte offset for time index searches
  if (segmentIndexSearchBy == SegmentIndexSearchBy::SEGMENT_ID)
    seekStart = searchValue * SEGMENT_INDEX_FILE_LINE_LENGTH;
  else if (segmentIndexSearchBy == SegmentIndexSearchBy::TIME_INDEX)
    seekStart = (searchValue / TIMESHIFT_SEGMENT_LENGTH_SECS) * SEGMENT_INDEX_FILE_LINE_LENGTH;

  kodi::vfs::CFile readFileHandle;
  if (readFileHandle.OpenFile(m_segmentIndexFilePath, ADDON_READ_NO_CACHE))
  {
    readFileHandle.Seek(seekStart);

    std::string line;
    bool foundSegmentOnDisk = false;
    while (readFileHandle.ReadLine(line))
    {
      const auto& values = StringUtils::Split(line, ",");

      if (values.size() == 3)
      {
        int segmentId = std::atoi(values[0].c_str());
        int timeIndexStart = std::atoi(values[1].c_str());
        int timeIndexEnd = std::atoi(values[2].c_str());

        if ((segmentIndexSearchBy == SegmentIndexSearchBy::SEGMENT_ID && searchValue == segmentId) ||
            (segmentIndexSearchBy == SegmentIndexSearchBy::TIME_INDEX && searchValue >= timeIndexStart && searchValue < timeIndexEnd))
        {
          entry.m_segmentId = segmentId;
          entry.m_timeIndexStart = timeIndexStart;
          entry.m_timeIndexEnd = timeIndexEnd;
          break;
        }
      }
    }

    readFileHandle.Close();
  }

  return entry;
}
