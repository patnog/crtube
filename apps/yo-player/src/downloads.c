// downloads - background queue that remuxes a video's streams into one .mp4 on disk (see downloads.h).

#include "app-config.h"
#include "localization.h"
#include "downloads.h"
#include "sidebar.h"
#include "stream-select.h"      // pickBestVideo / pickBestAudio
#include "mux-mp4.h"
#include "demux.h"              // VideoDemuxer + readVideoAu / readAudioAu
#include "extractor.h"
#include "settings.h"
#include "storage.h"
#include "subtitles.h"
#include "subtitle-translate.h"
#include "chapters.h"
#include "video-export.h"   // hand the finished file to the xmb

#include "vfs.h"                // renamePath/deleteFile + MAX_PATH_LEN
#include "thread.h"            // lwmutex + spawnJoinableThread
#include "string-utilities.h"   // strCopy
#include "font.h"
#include "ui/label.h"
#include "theme.h"
#include "gfx.h"
#include "dbg.h"
#include "http.h"
#include "path.h"
#include "pad.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define MAX_QUEUE          2048
#define OVERLAY_TEXT_SIZE  23
#define DOWNLOAD_TOAST_US  1000000ULL
#define DOWNLOAD_LIBRARY_DIR CRTUBE_DATA_DIR "/downloads"
#define DOWNLOAD_PLAYLISTS_DIR CRTUBE_DATA_DIR "/downloads/playlists"
#define DOWNLOAD_PLAYLIST_INDEX_PATH DOWNLOAD_PLAYLISTS_DIR "/index.txt"
#define DOWNLOAD_THUMB_CAP (96 * 1024)       // matches the grid's Watch Later / duration badge

typedef struct {
   char videoId[16];
   char title[160];
   char channelId[32];
   char audioTrackId[40];
   char activeSubtitleLanguage[16];
   int playbackAudioOverride;
   int playbackSubtitleOverride;
} QueueItem;

static struct {
   sys_lwmutex_t    mutex;         // guards queue[], count, workerSpawned
   QueueItem        queue[MAX_QUEUE];
   int              count;
   int              workerSpawned;
   sys_ppu_thread_t worker;

   volatile int     cancelAll;     // app exit: abort the current download and drain the queue
   volatile int     cancelActive;  // UI requested cancellation of activeId
   volatile int     finalizing;    // commit point: cancellation is no longer accepted
   volatile int     active;        // a download is currently running (drives the overlay)
   volatile int     percent;
   volatile unsigned int completionSerial; // incremented by the worker after a successful download
   char             activeTitle[160];
   char             activeId[16];  // videoId of the running download (for dedupe; valid while active)

   int              initialized;
   volatile int     spacePrompt;       // 0 none, 1 confirm (low remaining), 2 insufficient space
   volatile int     spaceDecision;    // -1 waiting, 0 cancel, 1 continue
   uint64_t         spaceEstimate;
   uint64_t         spaceAvailable;
} dl;

// The library manager has its own lazy worker and lock. It is NOT started from
// initDownloads(): startup must never enumerate the HDD, read sidecars, migrate
// MP4s, measure a directory tree, or wait for storage. The worker is created only
// after the user enters Downloads / opens its manager. Cache locks protect memory
// copies only; no VFS call, file copy, metadata parse, or delete may run while held.
static struct {
   sys_lwmutex_t mutex;
   sys_ppu_thread_t worker;
   int workerSpawned;
   volatile int stop;
   int refreshRequested;
   int migrationDone;
   int loading;
   int scanError;
   DownloadManagementItem completed[DOWNLOAD_MANAGEMENT_MAX_ITEMS];
   DownloadManagementItem failed[DOWNLOAD_MANAGEMENT_MAX_ITEMS];
   int completedCount;
   int failedCount;
   int deleteCount;
   char deleteIds[DOWNLOAD_MANAGEMENT_MAX_ITEMS][16];
   int deletingCount;
   char deletingIds[DOWNLOAD_MANAGEMENT_MAX_ITEMS][16];
   uint64_t usedBytes;
   uint64_t freeBytes;
   int statsReady;
} manager;

static Font  uiFont;
static Label overlayLabel;
static Label downloadToastLabel;
static uint64_t downloadToastShownAt;
static unsigned int consumedCompletionSerial;

// ---- filename ----

// the video id, which is always plain characters: the export refuses filenames with spaces or brackets,
// and the name the XMB ends up showing comes from the title handed to the export, not from this one.
static void buildDownloadPath(char *path, int cap, const char *videoId)
{
   snprintf(path, cap, "%s/%s.mp4", DOWNLOAD_LIBRARY_DIR, videoId);
}

static void buildSidecarPath(char *path, int cap, const char *videoPath, const char *extension)
{
   strCopy(path, cap, videoPath);
   char *dot = strrchr(path, '.');
   if (dot) *dot = 0;
   strncat(path, extension, (size_t)(cap - strlen(path) - 1));
}

static void buildSubtitlePath(char *path, int cap, const char *videoId, const char *languageCode)
{
   snprintf(path, cap, "%s/%s.%s.srt", DOWNLOAD_LIBRARY_DIR, videoId, languageCode);
}

static void buildSubtitleManifestPath(char *path, int cap, const char *videoId)
{
   snprintf(path, cap, "%s/%s.subs", DOWNLOAD_LIBRARY_DIR, videoId);
}

static void clearDownloadSubtitleSidecars(const char *videoId)
{
   char manifestPath[MAX_PATH_LEN], manifest[128], subtitlePath[MAX_PATH_LEN];
   buildSubtitleManifestPath(manifestPath, sizeof manifestPath, videoId);
   int length = readFile(manifestPath, manifest, sizeof manifest - 1);
   if (length > 0) {
      manifest[length] = 0;
      char *line = manifest;
      while (*line) {
         char *end = strpbrk(line, "\r\n");
         if (end) *end = 0;
         if (line[0]) {
            snprintf(subtitlePath, sizeof subtitlePath, "%s/%s.%s.srt", DOWNLOAD_LIBRARY_DIR, videoId, line);
            deleteFile(subtitlePath);
         }
         if (!end) break;
         line = end + 1;
         while (*line == '\r' || *line == '\n') line++;
      }
   }
   deleteFile(manifestPath);
}

static int downloadCancellationRequested(void)
{
   return dl.cancelAll || dl.cancelActive;
}

// Remove every library artifact belonging to this ID. The directory scan also catches
// language sidecars even if a crash/cancel happened before the .subs manifest was written.
static int removeDownloadArtifacts(const char *videoId)
{
   VfsDir dir;
   char name[256], match[256], path[MAX_PATH_LEN];
   VfsEntryType type;
   int failures = 0;
   size_t idLength = strlen(videoId);

   // Reopen the directory after each deletion. This avoids relying on whether a VFS
   // backend advances its directory cursor safely when the current entry is removed.
   for (;;) {
      int found = 0;
      if (openDir(DOWNLOAD_LIBRARY_DIR, &dir) != 0) {
         failures++;
         break;
      }
      int readResult;
      while ((readResult = readDir(&dir, name, sizeof name, &type)) > 0) {
         if (type != VFS_ENTRY_FILE || strncmp(name, videoId, idLength) != 0 || name[idLength] != '.') continue;
         strCopy(match, sizeof match, name);
         found = 1;
         break;
      }
      closeDir(&dir);
      if (readResult < 0) { failures++; break; }
      if (!found) break;
      snprintf(path, sizeof path, "%s/%s", DOWNLOAD_LIBRARY_DIR, match);
      if (deleteFile(path) != 0 || fileExists(path)) {
         logError("[dl] cleanup failed: %s\n", path);
         failures++;
         break;
      }
   }

   // The XMB staging directory contains only the exported MP4 for this item.
   if (getVideoStagingDir() && strcmp(DOWNLOAD_LIBRARY_DIR, getVideoStagingDir()) != 0) {
      snprintf(path, sizeof path, "%s/%s.mp4", getVideoStagingDir(), videoId);
      if (deleteFile(path) != 0 || fileExists(path)) {
         logError("[dl] staging cleanup failed: %s\n", path);
         failures++;
      }
   }
   return failures ? -1 : 0;
}

static int languageBaseMatches(const char *a, const char *b)
{
   if (!a || !b || !a[0] || !b[0]) return 0;
   int i = 0;
   while (a[i] && b[i] && a[i] != '-' && b[i] != '-') {
      char ca = a[i], cb = b[i];
      if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
      if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
      if (ca != cb) return 0;
      i++;
   }
   return i > 0 && (a[i] == 0 || a[i] == '-' || b[i] == 0 || b[i] == '-');
}

static void audioLanguageFromTrackId(const char *trackId, char *out, int cap)
{
   if (!out || cap <= 0) return;
   out[0] = 0;
   if (!trackId || !trackId[0]) return;
   int n = 0;
   while (trackId[n] && trackId[n] != '.' && n < cap - 1) { out[n] = trackId[n]; n++; }
   out[n] = 0;
   if (strcmp(out, "und") == 0 || strcmp(out, "unknown") == 0 || strcmp(out, "original") == 0)
      out[0] = 0;
}

static const CaptionTrack *findDownloadCaption(const StreamInfo *info, const char *languageCode)
{
   if (!info || !languageCode || !languageCode[0]) return NULL;
   const CaptionTrack *best = NULL;
   int bestRank = 99;
   for (int i = 0; i < info->captionCount; i++) {
      const CaptionTrack *track = &info->captions[i];
      if (!languageBaseMatches(track->languageCode, languageCode)) continue;
      int rank = track->isAutoTranslated ? 2 : track->isAutoGenerated ? 1 : 0;
      if (rank < bestRank) { best = track; bestRank = rank; }
   }
   return best;
}

static const CaptionTrack *findOriginalUploadCaption(const StreamInfo *info)
{
   if (!info) return NULL;
   const CaptionTrack *best = NULL;
   int bestRank = 99;
   for (int i = 0; i < info->captionCount; i++) {
      const CaptionTrack *track = &info->captions[i];
      if (!track->languageCode[0] || track->isAutoTranslated) continue;
      /* ASR is tied to the spoken source language; creator-uploaded captions
         can also be translated tracks when the audio track ID is absent. */
      int rank = track->isAutoGenerated ? 0 : 1;
      if (rank < bestRank) { best = track; bestRank = rank; }
   }
   return best;
}

static const CaptionTrack *findBestTranslatableDownloadCaption(const StreamInfo *info)
{
   const CaptionTrack *best = NULL;
   int bestRank = 99;
   if (!info) return NULL;
   for (int i = 0; i < info->captionCount; i++) {
      const CaptionTrack *track = &info->captions[i];
      if (!track->languageCode[0] || !track->isTranslatable || track->isAutoTranslated) continue;
      int rank = track->isAutoGenerated ? 1 : 0;
      if (rank < bestRank) { best = track; bestRank = rank; }
   }
   return best;
}

static int saveTranslatedDownloadSubtitle(const char *videoId, const StreamInfo *info,
                                          const char *targetLanguage, char *manifest,
                                          int *manifestUsed, int manifestCapacity)
{
   if (!targetLanguage || !targetLanguage[0] || !info || !manifest || !manifestUsed) return 0;
   const CaptionTrack *compatible = findDownloadCaption(info, targetLanguage);
   if (compatible && !compatible->isAutoTranslated) {
      // A native compatible track needs no translation, but still belongs beside the downloaded MP4.
      int alreadySaved = 0;
      char savedManifest[64];
      strCopy(savedManifest, sizeof savedManifest, manifest);
      char *line = savedManifest;
      while (*line) {
         char *end = strpbrk(line, "\r\n");
         if (end) *end = 0;
         if (languageBaseMatches(line, compatible->languageCode)) alreadySaved = 1;
         if (!end) break;
         line = end + 1;
         while (*line == '\r' || *line == '\n') line++;
      }
      if (alreadySaved) return 0;
      char path[MAX_PATH_LEN];
      buildSubtitlePath(path, sizeof path, videoId, compatible->languageCode);
      int rc = saveSubtitlesSrt(compatible->url, path);
      if (rc == 0 && *manifestUsed < manifestCapacity - 1) {
         int written = snprintf(manifest + *manifestUsed, manifestCapacity - (size_t)*manifestUsed,
                                "%s\n", compatible->languageCode);
         if (written > 0 && written < manifestCapacity - *manifestUsed) *manifestUsed += written;
         else { deleteFile(path); rc = -1; }
      } else if (rc == 0) { deleteFile(path); rc = -1; }
      return rc;
   }

   const CaptionTrack *source = findBestTranslatableDownloadCaption(info);
   if (!source) return 0;

   SubtitleTrack *translated = malloc(sizeof *translated);
   if (!translated) return -1;
   int rc = fetchSubtitles(source->url, translated);
   SubtitleTranslation control;
   memset(&control, 0, sizeof control);
   if (rc == 0 && translated->count > 0)
      rc = translateSubtitles(translated, targetLanguage, &control);
   if (rc == 0 && !control.stopped && !control.cancel && translated->count > 0) {
      char path[MAX_PATH_LEN];
      buildSubtitlePath(path, sizeof path, videoId, targetLanguage);
      rc = saveSubtitleTrackSrt(translated, path);
      if (rc == 0 && *manifestUsed < manifestCapacity - 1) {
         int written = snprintf(manifest + *manifestUsed, manifestCapacity - (size_t)*manifestUsed,
                                "%s\n", targetLanguage);
         if (written > 0 && written < manifestCapacity - *manifestUsed) *manifestUsed += written;
         else { deleteFile(path); rc = -1; }
      } else if (rc == 0) {
         deleteFile(path);
         rc = -1;
      }
      if (rc == 0) logInfo("[dl] translated subtitle saved for %s (%s from %s)\n",
                           videoId, targetLanguage, source->languageCode);
   }
   free(translated);
   return rc;
}

static int saveDownloadSubtitles(const char *videoId, const StreamInfo *info,
                                 const char *primaryLanguage, const char *secondaryLanguage,
                                 int forcePrimary)
{
   char manifestPath[MAX_PATH_LEN], subtitlePath[MAX_PATH_LEN];
   char manifest[64] = "";
   char resolvedPrimaryLanguage[12] = "";
   int used = 0, saved = 0;
   clearDownloadSubtitleSidecars(videoId);
   if (forcePrimary || getDownloadPrimarySubtitlesEnabled()) {
      const CaptionTrack *track = (primaryLanguage && primaryLanguage[0]) ?
         findDownloadCaption(info, primaryLanguage) : findOriginalUploadCaption(info);
      /* A muxed one-track MP4 may not expose audioTrackId. In that case use the
         creator's source caption (or its ASR track) as the original-language match. */
      if (!track && (!primaryLanguage || !primaryLanguage[0]))
         track = findOriginalUploadCaption(info);
      if (track) {
         buildSubtitlePath(subtitlePath, sizeof subtitlePath, videoId, track->languageCode);
         if (saveSubtitlesSrt(track->url, subtitlePath) == 0) {
            used += snprintf(manifest + used, sizeof manifest - (size_t)used, "%s\n", track->languageCode);
            strCopy(resolvedPrimaryLanguage, sizeof resolvedPrimaryLanguage, track->languageCode);
            saved++;
         } else logWarn("[dl] primary subtitles unavailable for %s (%s)\n", videoId, track->languageCode);
      }
   }
   if (secondaryLanguage && secondaryLanguage[0] && strcmp(secondaryLanguage, "off") != 0 &&
       (!saved || !languageBaseMatches(resolvedPrimaryLanguage, secondaryLanguage))) {
      const CaptionTrack *track = findDownloadCaption(info, secondaryLanguage);
      if (track) {
         int duplicate = saved && languageBaseMatches(resolvedPrimaryLanguage, track->languageCode);
         if (!duplicate) {
            buildSubtitlePath(subtitlePath, sizeof subtitlePath, videoId, track->languageCode);
            if (saveSubtitlesSrt(track->url, subtitlePath) == 0) {
               if (used < (int)sizeof manifest - 1)
                  used += snprintf(manifest + used, sizeof manifest - (size_t)used, "%s\n", track->languageCode);
               saved++;
            } else logWarn("[dl] secondary subtitles unavailable for %s (%s)\n", videoId, track->languageCode);
         }
      }
   }
   const char *targetLanguage = getSubtitleLanguage();
   int targetMatchesPrimary = targetLanguage && targetLanguage[0] &&
      (forcePrimary || getDownloadPrimarySubtitlesEnabled()) &&
      primaryLanguage && primaryLanguage[0] &&
      languageBaseMatches(targetLanguage, primaryLanguage);
   int targetMatchesSecondary = targetLanguage && targetLanguage[0] &&
      secondaryLanguage && secondaryLanguage[0] && strcmp(secondaryLanguage, "off") != 0 &&
      languageBaseMatches(targetLanguage, secondaryLanguage);
   if (targetMatchesPrimary || targetMatchesSecondary) {
      int previousUsed = used;
      int translatedRc = saveTranslatedDownloadSubtitle(videoId, info, targetLanguage,
                                                         manifest, &used, sizeof manifest);
      if (translatedRc == 0 && used > previousUsed) saved++;
      else if (translatedRc < 0)
         logWarn("[dl] preferred subtitle unavailable for %s (%s, rc=%d)\n",
                 videoId, targetLanguage, translatedRc);
   }
   buildSubtitleManifestPath(manifestPath, sizeof manifestPath, videoId);
   if (saved && writeFile(manifestPath, manifest, (uint64_t)used) != 0)
      logWarn("[dl] subtitle manifest write failed for %s\n", videoId);
   else if (!saved) deleteFile(manifestPath);
   return saved;
}

static const StreamFormat *findDownloadAudioTrack(const StreamInfo *info, const char *trackId)
{
   if (!info || !trackId || !trackId[0]) return NULL;
   const StreamFormat *best = NULL;
   for (int i = 0; i < info->formatCount; i++) {
      const StreamFormat *format = &info->formats[i];
      if (!format->hasAudio || format->hasVideo || format->needsCipher || !format->url[0] ||
          strcmp(format->container, "mp4") != 0 || strcmp(format->audioTrackId, trackId) != 0)
         continue;
      if (!best || format->itag == 140) best = format;
   }
   return best;
}

static int validDownloadId(const char *id)
{
   if (!id || strlen(id) != 11) return 0;
   for (int i = 0; i < 11; i++) {
      char c = id[i];
      if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-')) return 0;
   }
   return 1;
}

static int compareDownloadText(const char *a, const char *b)
{
   while (*a && *b) {
      unsigned char ca = (unsigned char)*a++, cb = (unsigned char)*b++;
      if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
      if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
      if (ca != cb) return ca < cb ? -1 : 1;
   }
   return (*a != 0) - (*b != 0);
}

static void saveDownloadMetadata(const char *videoPath, const StreamInfo *info, const char *fallbackTitle,
                                 const char *publishedDate, const char *viewCount, const char *likeCount,
                                 const char *channelId)
{
   char path[MAX_PATH_LEN];
   buildSidecarPath(path, sizeof path, videoPath, ".meta");
   const char *title = info->title[0] ? info->title : fallbackTitle;
   const char *description = info->description ? info->description : "";
   size_t capacity = strlen(title) + strlen(info->author) + strlen(publishedDate ? publishedDate : "") +
                     strlen(viewCount ? viewCount : "") + strlen(likeCount ? likeCount : LOC(STR_OFFLINE)) +
                     strlen(channelId ? channelId : "") + strlen(description) + 96;
   char *data = (char *)malloc(capacity);
   if (!data) {
      logWarn("[dl] metadata allocation failed for %s\n", videoPath);
      return;
   }
   int length = snprintf(data, capacity, "%s\n%s\n#CRTMETA3\n%s\n%s\n%s\n%d\n%s\n%s",
                         title, info->author, publishedDate ? publishedDate : "",
                         viewCount ? viewCount : "", likeCount ? likeCount : LOC(STR_OFFLINE),
                         info->durationSeconds > 0 ? info->durationSeconds : 0,
                         channelId ? channelId : "", description);
   if (length > 0 && (size_t)length < capacity) {
      if (writeFile(path, data, (uint64_t)length) != 0)
         logWarn("[dl] metadata write failed for %s\n", videoPath);
   }
   free(data);
}

static void saveDownloadChapters(const char *videoId, const ChapterList *chapters)
{
   if (!chapters || chapters->count <= 0) return;
   char path[MAX_PATH_LEN], data[4096];
   snprintf(path, sizeof path, "%s/%s.chapters", DOWNLOAD_LIBRARY_DIR, videoId);
   int used = 0;
   for (int i = 0; i < chapters->count && used < (int)sizeof data - 1; i++) {
      int n = snprintf(data + used, sizeof data - used, "%d\t%s\n",
                       (int)chapters->chapters[i].start, chapters->chapters[i].title);
      if (n <= 0 || n >= (int)sizeof data - used) break;
      used += n;
   }
   if (used > 0 && writeFile(path, data, (uint64_t)used) != 0)
      logWarn("[dl] chapter metadata write failed for %s\n", videoId);
}

int loadDownloadedChapters(const char *videoPath, ChapterList *chapters)
{
   if (!chapters) return 0;
   chapters->count = 0;
   const char *base = strrchr(videoPath, '/');
   base = base ? base + 1 : videoPath;
   if (strlen(base) != 15 || strcmp(base + 11, ".mp4") != 0) return 0;
   char path[MAX_PATH_LEN], data[4096];
   snprintf(path, sizeof path, "%s/%.*s.chapters", DOWNLOAD_LIBRARY_DIR, 11, base);
   int length = readFile(path, data, sizeof data - 1);
   if (length <= 0) return 0;
   data[length] = 0;
   char *line = data;
   while (*line && chapters->count < MAX_CHAPTERS) {
      char *end = strchr(line, '\n');
      if (end) *end = 0;
      char *tab = strchr(line, '\t');
      if (tab) {
         *tab++ = 0;
         char *numberEnd = NULL;
         long seconds = strtol(line, &numberEnd, 10);
         if (numberEnd != line && !*numberEnd && seconds >= 0 && tab[0]) {
            Chapter *chapter = &chapters->chapters[chapters->count++];
            chapter->start = (float)seconds;
            strCopy(chapter->title, sizeof chapter->title, tab);
         }
      }
      if (!end) break;
      line = end + 1;
   }
   for (int i = 1; i < chapters->count; i++)
      if (chapters->chapters[i].start <= chapters->chapters[i - 1].start) { chapters->count = 0; break; }
   return chapters->count;
}

static void saveDownloadThumbnail(const char *videoPath, const char *videoId)
{
   char path[MAX_PATH_LEN], url[128];
   uint8_t *jpeg = (uint8_t *)malloc(DOWNLOAD_THUMB_CAP);
   if (!jpeg) return;
   buildSidecarPath(path, sizeof path, videoPath, ".jpg");
   snprintf(url, sizeof url, "https://i.ytimg.com/vi/%s/mqdefault.jpg", videoId);
   HttpHeader headers[] = {
      { "User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/125.0.0.0 Safari/537.36" },
      { "Accept-Encoding", "identity" }
   };
   int length = 0, status = 0;
   int rc = fetchHttp("GET", url, headers, 2, NULL, 0, (char *)jpeg, DOWNLOAD_THUMB_CAP, &length, &status);
   if (rc == 0 && status == 200 && length > 0) {
      if (writeFile(path, (const char *)jpeg, (uint64_t)length) != 0)
         logWarn("[dl] thumbnail write failed for %s\n", videoId);
   } else {
      logWarn("[dl] thumbnail fetch failed for %s rc=%d status=%d\n", videoId, rc, status);
   }
   free(jpeg);
}

int loadDownloadedChannelId(const char *videoPath, char *channelId, int channelIdCap)
{
   if (!videoPath || !channelId || channelIdCap <= 0) return -1;
   channelId[0] = 0;
   char path[MAX_PATH_LEN], data[3000];
   buildSidecarPath(path, sizeof path, videoPath, ".meta");
   int length = readFile(path, data, sizeof data - 1);
   if (length <= 0) return -1;
   data[length] = 0;
   char *marker = strstr(data, "#CRTMETA3\n");
   if (!marker) return -1;
   char *line = marker + 10;
   for (int i = 0; i < 4; i++) {
      line = strchr(line, '\n');
      if (!line) return -1;
      line++;
   }
   char *end = strchr(line, '\n');
   if (end) *end = 0;
   if (!line[0]) return -1;
   strCopy(channelId, channelIdCap, line);
   return channelId[0] ? 0 : -1;
}

int loadDownloadedMetadata(const char *videoPath, char *title, int titleCap,
                           char *author, int authorCap, char *description, int descriptionCap,
                           char *publishedDate, int publishedCap,
                           char *viewCount, int viewsCap, char *likeCount, int likesCap)
{
   char path[MAX_PATH_LEN];
   const int dataCapacity = 64 * 1024;
   char *data = (char *)malloc((size_t)dataCapacity);
   if (!data) return -1;
   buildSidecarPath(path, sizeof path, videoPath, ".meta");
   if (publishedDate && publishedCap > 0) publishedDate[0] = 0;
   if (viewCount && viewsCap > 0) viewCount[0] = 0;
   if (likeCount && likesCap > 0) likeCount[0] = 0;
   int length = readFile(path, data, dataCapacity - 1);
   if (length <= 0) { free(data); return -1; }
   data[length] = 0;
   char *first = strchr(data, '\n');
   if (!first) { free(data); return -1; }
   *first++ = 0;
   char *second = strchr(first, '\n');
   if (!second) { free(data); return -1; }
   *second++ = 0;
   if (data[0] && title && titleCap > 0) strCopy(title, titleCap, data);
   if (first[0] && author && authorCap > 0) strCopy(author, authorCap, first);
   if (strncmp(second, "#CRTMETA3\n", 10) == 0 ||
       strncmp(second, "#CRTMETA2\n", 10) == 0) {
      int hasChannelId = strncmp(second, "#CRTMETA3\n", 10) == 0;
      char *line = second + 10;
      char *publishedEnd = strchr(line, '\n');
      if (!publishedEnd) { free(data); return -1; }
      *publishedEnd++ = 0;
      char *viewsEnd = strchr(publishedEnd, '\n');
      if (!viewsEnd) { free(data); return -1; }
      *viewsEnd++ = 0;
      char *likesEnd = strchr(viewsEnd, '\n');
      if (!likesEnd) { free(data); return -1; }
      *likesEnd++ = 0;
      char *durationEnd = strchr(likesEnd, '\n');
      if (!durationEnd) { free(data); return -1; }
      *durationEnd++ = 0;
      if (hasChannelId) {
         char *descriptionStart = strchr(durationEnd, '\n');
         if (descriptionStart) durationEnd = descriptionStart + 1;
         else durationEnd += strlen(durationEnd);
      }
      if (publishedDate && publishedCap > 0 && line[0]) strCopy(publishedDate, publishedCap, line);
      if (viewCount && viewsCap > 0 && publishedEnd[0]) strCopy(viewCount, viewsCap, publishedEnd);
      if (likeCount && likesCap > 0 && viewsEnd[0]) strCopy(likeCount, likesCap, viewsEnd);
      if (description && descriptionCap > 0) strCopy(description, descriptionCap, durationEnd);
   } else if (strncmp(second, "#CRTMETA1\n", 10) == 0) {
      char *line = second + 10;
      char *publishedEnd = strchr(line, '\n');
      if (!publishedEnd) { free(data); return -1; }
      *publishedEnd++ = 0;
      char *viewsEnd = strchr(publishedEnd, '\n');
      if (!viewsEnd) { free(data); return -1; }
      *viewsEnd++ = 0;
      char *likesEnd = strchr(viewsEnd, '\n');
      if (!likesEnd) { free(data); return -1; }
      *likesEnd++ = 0;
      if (publishedDate && publishedCap > 0 && line[0]) strCopy(publishedDate, publishedCap, line);
      if (viewCount && viewsCap > 0 && publishedEnd[0]) strCopy(viewCount, viewsCap, publishedEnd);
      if (likeCount && likesCap > 0 && viewsEnd[0]) strCopy(likeCount, likesCap, viewsEnd);
      if (description && descriptionCap > 0) strCopy(description, descriptionCap, likesEnd);
   } else if (description && descriptionCap > 0) {
      strCopy(description, descriptionCap, second);
   }
   free(data);
   return 0;
}

static void saveDownloadPlaybackInfo(const char *videoPath, const StreamFormat *video,
                                     const StreamFormat *audio, const char *audioLanguage,
                                     int audioRate, int audioChannels)
{
   char path[MAX_PATH_LEN], data[320];
   buildSidecarPath(path, sizeof path, videoPath, ".avmeta");
   const char *audioName = audio && audio->audioTrackName[0] ? audio->audioTrackName :
                           (video && video->audioTrackName[0] ? video->audioTrackName : "");
   int length = snprintf(data, sizeof data, "%d\n%d\n%d\n%d\n%d\n%s\n%s\n%d\n%d\n",
                         video ? video->itag : 0, video ? video->width : 0,
                         video ? video->height : 0, video ? video->fps : 0,
                         audio ? audio->itag : (video && video->hasAudio ? video->itag : 0),
                         audioLanguage ? audioLanguage : "", audioName,
                         audioRate, audioChannels);
   if (length > 0 && (size_t)length < sizeof data &&
       writeFile(path, data, (uint64_t)length) != 0)
      logWarn("[dl] playback metadata write failed for %s\n", videoPath);
}

int loadDownloadedPlaybackInfo(const char *videoPath, DownloadPlaybackInfo *info)
{
   if (!videoPath || !info) return -1;
   memset(info, 0, sizeof *info);
   char path[MAX_PATH_LEN], data[256];
   buildSidecarPath(path, sizeof path, videoPath, ".avmeta");
   int length = readFile(path, data, sizeof data - 1);
   if (length <= 0) return -1;
   data[length] = 0;
   char *line = data;
   char *next;
   int *values[] = { &info->videoItag, &info->width, &info->height, &info->fps, &info->audioItag };
   for (int i = 0; i < 5; i++) {
      next = strchr(line, '\n');
      if (!next) return -1;
      *next++ = 0;
      *values[i] = atoi(line);
      line = next;
   }
   next = strchr(line, '\n');
   if (!next) return -1;
   *next++ = 0;
   strCopy(info->audioLanguage, sizeof info->audioLanguage, line);
   line = next;
   next = strchr(line, '\n');
   if (next) *next = 0;
   strCopy(info->audioName, sizeof info->audioName, line);
   line = next ? next + 1 : line + strlen(line);
   next = strchr(line, '\n');
   if (next) *next = 0;
   if (line[0]) info->audioRate = atoi(line);
   line = next ? next + 1 : line + strlen(line);
   next = strchr(line, '\n');
   if (next) *next = 0;
   if (line[0]) info->audioChannels = atoi(line);
   return 0;
}

static uint32_t downloadReadBe32(const uint8_t *p)
{
   return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
          ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t downloadReadBe64(const uint8_t *p)
{
   return ((uint64_t)downloadReadBe32(p) << 32) | downloadReadBe32(p + 4);
}

// Read only the MP4 movie header. This also supplies duration for files downloaded
// before duration was added to the metadata sidecar.
static int readDownloadedMp4Duration(const char *videoPath)
{
   VideoSource source;
   if (openVideoSource(&source, videoPath) != 0) return 0;

   uint64_t fileSize = getVideoSourceSize(&source);
   uint64_t moovStart = 0, moovEnd = 0, pos = 0;
   for (int guard = 0; guard < 256 && pos + 8 <= fileSize; guard++) {
      uint8_t box[16];
      if (readVideoSourceAt(&source, pos, box, 8) != 0) break;
      uint64_t boxSize = downloadReadBe32(box);
      uint32_t boxType = downloadReadBe32(box + 4);
      uint64_t headerSize = 8;
      if (boxSize == 1) {
         if (readVideoSourceAt(&source, pos + 8, box + 8, 8) != 0) break;
         boxSize = downloadReadBe64(box + 8);
         headerSize = 16;
      } else if (boxSize == 0) {
         boxSize = fileSize - pos;
      }
      if (boxSize < headerSize || pos + boxSize > fileSize) break;
      if (boxType == 0x6D6F6F76) {
         moovStart = pos + headerSize;
         moovEnd = pos + boxSize;
         break;
      }
      pos += boxSize;
   }

   int durationSeconds = 0;
   if (moovStart) {
      pos = moovStart;
      for (int guard = 0; guard < 64 && pos + 8 <= moovEnd; guard++) {
         uint8_t box[16];
         if (readVideoSourceAt(&source, pos, box, 8) != 0) break;
         uint64_t boxSize = downloadReadBe32(box);
         uint32_t boxType = downloadReadBe32(box + 4);
         uint64_t headerSize = 8;
         if (boxSize == 1) {
            if (readVideoSourceAt(&source, pos + 8, box + 8, 8) != 0) break;
            boxSize = downloadReadBe64(box + 8);
            headerSize = 16;
         } else if (boxSize == 0) {
            boxSize = moovEnd - pos;
         }
         if (boxSize < headerSize || pos + boxSize > moovEnd) break;
         if (boxType == 0x6D766864) {
            uint8_t mvhd[32];
            if (readVideoSourceAt(&source, pos + headerSize, mvhd, sizeof mvhd) == 0) {
               uint32_t timescale = mvhd[0] == 1 ? downloadReadBe32(mvhd + 20)
                                                  : downloadReadBe32(mvhd + 12);
               uint64_t ticks = mvhd[0] == 1 ? downloadReadBe64(mvhd + 24)
                                              : downloadReadBe32(mvhd + 16);
               if (timescale) durationSeconds = (int)(ticks / timescale);
            }
            break;
         }
         pos += boxSize;
      }
   }

   closeVideoSource(&source);
   return durationSeconds > 0 ? durationSeconds : 0;
}

static int loadDownloadedDuration(const char *videoPath)
{
   char path[MAX_PATH_LEN], data[3000];
   buildSidecarPath(path, sizeof path, videoPath, ".dur");
   int length = readFile(path, data, sizeof data - 1);
   if (length > 0) {
      data[length] = 0;
      int cached = atoi(data);
      if (cached > 0) return cached;
   }

   buildSidecarPath(path, sizeof path, videoPath, ".meta");
   length = readFile(path, data, sizeof data - 1);
   if (length > 0) {
      data[length] = 0;
      char *first = strchr(data, '\n');
      char *second = first ? strchr(first + 1, '\n') : NULL;
      if (second && (strncmp(second + 1, "#CRTMETA2\n", 10) == 0 || strncmp(second + 1, "#CRTMETA3\n", 10) == 0)) {
         char *line = second + 11;
         for (int i = 0; i < 3; i++) {
            line = strchr(line, '\n');
            if (!line) break;
            line++;
         }
         if (line && *line) {
            char *end = strchr(line, '\n');
            if (end) *end = 0;
            int duration = atoi(line);
            if (duration > 0) return duration;
         }
      }
   }

   int duration = readDownloadedMp4Duration(videoPath);
   if (duration > 0) {
      char value[16];
      snprintf(value, sizeof value, "%d", duration);
      buildSidecarPath(path, sizeof path, videoPath, ".dur");
      writeFile(path, value, (uint64_t)strlen(value));
   }
   return duration;
}

int saveDownloadedChannelId(const char *videoPath, const char *channelId)
{
   if (!videoPath || !channelId || !channelId[0]) return -1;
   char title[256] = "", author[128] = "", description[16384] = "";
   char published[24] = "", views[32] = "", likes[32] = "";
   if (loadDownloadedMetadata(videoPath, title, sizeof title, author, sizeof author,
                              description, sizeof description, published, sizeof published,
                              views, sizeof views, likes, sizeof likes) != 0) {
      // Older library entries may have no metadata sidecar. Create a minimal
      // one rather than losing the resolved channel ID for those downloads.
      const char *base = strrchr(videoPath, '/');
      base = base ? base + 1 : videoPath;
      strCopy(title, sizeof title, base);
      char *extension = strrchr(title, '.');
      if (extension) *extension = 0;
      strCopy(author, sizeof author, LOC(STR_DOWNLOADED_AUTHOR));
      description[0] = published[0] = views[0] = 0;
      strCopy(likes, sizeof likes, LOC(STR_OFFLINE));
   }
   int duration = loadDownloadedDuration(videoPath);
   char path[MAX_PATH_LEN];
   buildSidecarPath(path, sizeof path, videoPath, ".meta");
   size_t capacity = strlen(title) + strlen(author) + strlen(published) + strlen(views) +
                     strlen(likes) + strlen(channelId) + strlen(description) + 96;
   char *data = (char *)malloc(capacity);
   if (!data) return -1;
   int length = snprintf(data, capacity, "%s\n%s\n#CRTMETA3\n%s\n%s\n%s\n%d\n%s\n%s",
                         title, author, published, views, likes, duration,
                         channelId, description);
   int rc = (length > 0 && (size_t)length < capacity)
          ? writeFile(path, data, (uint64_t)length) : -1;
   free(data);
   return rc;
}

unsigned int getDownloadLibraryRevision(void)
{
   return dl.completionSerial;
}

int getDownloadedVideos(SearchResults *out, int sortAZ)
{
   memset(out, 0, sizeof *out);
   makeDir(DOWNLOAD_LIBRARY_DIR);
   VfsDir dir;
   if (openDir(DOWNLOAD_LIBRARY_DIR, &dir) != 0) return -1;
   char name[256];
   VfsEntryType type;
   while (out->count < MAX_SEARCH_RESULTS && readDir(&dir, name, sizeof name, &type) > 0) {
      if (type != VFS_ENTRY_FILE || strlen(name) != 15 || strcmp(name + 11, ".mp4") != 0) continue;
      name[11] = 0;
      if (!validDownloadId(name)) continue;
      char path[MAX_PATH_LEN];
      snprintf(path, sizeof path, "%s/%s.mp4", DOWNLOAD_LIBRARY_DIR, name);
      VfsStat stat;
      if (statPath(path, &stat) != 0 || stat.isDir) continue;
      SearchResult *item = &out->items[out->count++];
      memset(item, 0, sizeof *item);
      strCopy(item->videoId, sizeof item->videoId, name);
      strCopy(item->title, sizeof item->title, name);
      strCopy(item->author, sizeof item->author, LOC(STR_DOWNLOADED_AUTHOR));
      int duration = loadDownloadedDuration(path);
      if (duration > 0) {
         int hours = duration / 3600;
         int minutes = (duration / 60) % 60;
         int seconds = duration % 60;
         if (hours > 0)
            snprintf(item->duration, sizeof item->duration, "%d:%02d:%02d", hours, minutes, seconds);
         else
            snprintf(item->duration, sizeof item->duration, "%d:%02d", minutes, seconds);
      }
      item->isLocalDownload = 1;
      item->downloadedAt = stat.mtime;
      char description[16384], published[24], views[32], likes[32];
      loadDownloadedMetadata(path, item->title, sizeof item->title,
                             item->author, sizeof item->author,
                             description, sizeof description,
                             published, sizeof published, views, sizeof views, likes, sizeof likes);
      loadDownloadedChannelId(path, item->channelId, sizeof item->channelId);
   }
   closeDir(&dir);
   for (int i = 1; i < out->count; i++) {
      SearchResult item = out->items[i];
      int j = i;
      while (j > 0) {
         int before = sortAZ ? compareDownloadText(item.title, out->items[j - 1].title) < 0
                             : item.downloadedAt > out->items[j - 1].downloadedAt;
         if (!before) break;
         out->items[j] = out->items[j - 1];
         j--;
      }
      out->items[j] = item;
   }
   return out->count;
}

int getDownloadedVideoPath(const char *videoId, char *path, int cap)
{
   if (!validDownloadId(videoId) || !path || cap <= 0) return -1;
   snprintf(path, cap, "%s/%s.mp4", DOWNLOAD_LIBRARY_DIR, videoId);
   return fileExists(path) ? 0 : -1;
}

int getDownloadedSubtitleTracks(const char *videoPath, CaptionTrack *out, int capacity)
{
   if (!videoPath || !out || capacity <= 0) return 0;
   const char *base = strrchr(videoPath, '/');
   base = base ? base + 1 : videoPath;
   char videoId[16];
   if (strlen(base) != 15 || strcmp(base + 11, ".mp4") != 0) return 0;
   memcpy(videoId, base, 11); videoId[11] = 0;
   if (!validDownloadId(videoId)) return 0;
   char manifestPath[MAX_PATH_LEN], manifest[128];
   buildSubtitleManifestPath(manifestPath, sizeof manifestPath, videoId);
   int length = readFile(manifestPath, manifest, sizeof manifest - 1);
   if (length <= 0) return 0;
   manifest[length] = 0;
   int count = 0;
   char *line = manifest;
   while (*line && count < capacity) {
      char *end = strpbrk(line, "\r\n");
      if (end) *end = 0;
      if (line[0]) {
         CaptionTrack *track = &out[count];
         memset(track, 0, sizeof *track);
         strCopy(track->languageCode, sizeof track->languageCode, line);
         strCopy(track->name, sizeof track->name, line);
         snprintf(track->url, sizeof track->url, "%s/%s.%s.srt", DOWNLOAD_LIBRARY_DIR, videoId, line);
         track->isLocalFile = 1;
         if (fileExists(track->url)) count++;
      }
      if (!end) break;
      line = end + 1;
      while (*line == '\r' || *line == '\n') line++;
   }
   // Put the preferred regional/manual language first so downloaded playback starts with it.
   const char *preferredLanguage = getSubtitleLanguage();
   if (count > 1 && preferredLanguage && preferredLanguage[0]) {
      for (int i = 1; i < count; i++) {
         if (languageBaseMatches(out[i].languageCode, preferredLanguage)) {
            CaptionTrack preferred = out[i];
            out[i] = out[0];
            out[0] = preferred;
            break;
         }
      }
   }
   return count;
}

int deleteDownloadedVideo(const char *videoId)
{
   if (!validDownloadId(videoId)) return -1;
   char path[MAX_PATH_LEN];
   snprintf(path, sizeof path, "%s/%s.mp4", DOWNLOAD_LIBRARY_DIR, videoId);
   if (deleteFile(path) != 0) return -1;
   snprintf(path, sizeof path, "%s/%s.meta", DOWNLOAD_LIBRARY_DIR, videoId);
   deleteFile(path);
   snprintf(path, sizeof path, "%s/%s.avmeta", DOWNLOAD_LIBRARY_DIR, videoId);
   deleteFile(path);
   snprintf(path, sizeof path, "%s/%s.jpg", DOWNLOAD_LIBRARY_DIR, videoId);
   deleteFile(path);
   snprintf(path, sizeof path, "%s/%s.chapters", DOWNLOAD_LIBRARY_DIR, videoId);
   deleteFile(path);
   snprintf(path, sizeof path, "%s/%s.failed", DOWNLOAD_LIBRARY_DIR, videoId);
   deleteFile(path);
   clearDownloadSubtitleSidecars(videoId);
   return 0;
}

// ---- the remux itself ----

// remux the video (and optional audio) url into one .mp4 at outPath. reads elementary access units from
// the demuxers and writes MP4 samples, checking cancelAll each unit. 0 on a complete file, -1 otherwise
// (the partial file is removed by the caller).
static int remux(const char *videoUrl, const char *audioUrl, const char *outPath,
                 int *audioRateOut, int *audioChannelsOut)
{
   VideoDemuxer *video = (VideoDemuxer *)malloc(sizeof *video);
   VideoDemuxer *audio = audioUrl ? (VideoDemuxer *)malloc(sizeof *audio) : NULL;
   if (!video || (audioUrl && !audio)) { free(video); free(audio); return -1; }

   int result = -1;
   int videoOpen = 0, separateAudioOpen = 0, muxedAudio = 0;
   if (audioRateOut) *audioRateOut = 0;
   if (audioChannelsOut) *audioChannelsOut = 0;
   Mp4Muxer mux;

   if (openVideoDemuxer(video, videoUrl) != 0) { logError("[dl] video demux open failed\n"); goto cleanup; }
   videoOpen = 1;
   if (audio && openAudioDemuxer(audio, audioUrl) == 0) separateAudioOpen = 1;
   else if (video->hasAudio && video->audioRate > 0 && video->audioChannels > 0) muxedAudio = 1;

   if (audioRateOut) *audioRateOut = separateAudioOpen ? audio->audioRate : (muxedAudio ? video->audioRate : 0);
   if (audioChannelsOut) *audioChannelsOut = separateAudioOpen ? audio->audioChannels : (muxedAudio ? video->audioChannels : 0);

   const uint8_t *audioConfig = separateAudioOpen ? audio->audioConfig
                               : (muxedAudio ? video->audioConfig : NULL);
   int audioConfigSize = separateAudioOpen ? audio->audioConfigSize
                        : (muxedAudio ? video->audioConfigSize : 0);

   if (openMp4Muxer(&mux, outPath, &video->h264, video->width, video->height, video->frameDurationNs,
                    separateAudioOpen ? audio->audioRate : (muxedAudio ? video->audioRate : 0),
                    separateAudioOpen ? audio->audioChannels : (muxedAudio ? video->audioChannels : 0),
                    audioConfig, audioConfigSize) != 0)
      goto cleanup;

   logInfo("[dl] remux audio source=%s\\n",
           separateAudioOpen ? "separate" : (muxedAudio ? "muxed" : "none"));

   // Muxed MP4 sources queue AAC while readVideoAu advances their video timeline.
   // Separate DASH audio sources are read directly from their own demuxer.
   VideoAu videoAu;
   AudioAu audioAu;
   int videoRc = readVideoAu(video, &videoAu);
   int audioRc = separateAudioOpen ? readAudioAu(audio, &audioAu)
                 : (muxedAudio ? takeAudioAu(video, &audioAu) : 0);
   uint64_t total = video->durationNs;
   int failed = videoRc != 1 || audioRc < 0;
   unsigned int videoSamplesWritten = 0;
   uint64_t lastVideoPts = 0;

   while (!failed && !downloadCancellationRequested() && (videoRc == 1 || audioRc == 1)) {
      if (videoRc == 1 && (audioRc != 1 || videoAu.pts <= audioAu.pts)) {
         if (writeMp4Video(&mux, videoAu.data, videoAu.size, videoAu.pts, videoAu.keyframe)) { failed = 1; break; }
         videoSamplesWritten++;
         lastVideoPts = videoAu.pts;
         if (total) { uint64_t done = videoAu.pts * 100 / total; dl.percent = done > 100 ? 100 : (int)done; }
         videoRc = readVideoAu(video, &videoAu);
         if (videoRc < 0) { failed = 1; break; }
         if (muxedAudio) audioRc = takeAudioAu(video, &audioAu);
      } else {
         if (writeMp4Audio(&mux, audioAu.data, audioAu.size, audioAu.pts)) { failed = 1; break; }
         audioRc = separateAudioOpen ? readAudioAu(audio, &audioAu)
                   : (muxedAudio ? takeAudioAu(video, &audioAu) : 0);
         if (audioRc < 0) { failed = 1; break; }
      }
   }

   if (closeMp4Muxer(&mux)) failed = 1;
   if (videoSamplesWritten == 0) failed = 1;
   if (total && videoSamplesWritten > 0) {
      uint64_t tolerance = video->frameDurationNs ? video->frameDurationNs * 3 : 500000000ULL;
      if (lastVideoPts + tolerance < total) {
         logError("[dl] video stream ended early: wrote %u samples, last PTS=%llu duration=%llu\\n",
                  videoSamplesWritten, (unsigned long long)lastVideoPts, (unsigned long long)total);
         failed = 1;
      }
   }
   if (!failed && !downloadCancellationRequested()) { dl.percent = 100; result = 0; }

cleanup:
   if (videoOpen) closeVideoDemuxer(video);
   if (separateAudioOpen) closeVideoDemuxer(audio);
   free(video);
   free(audio);
   return result;
}

static void formatEstimatedSpace(uint64_t bytes, char *out, int capacity)
{
   const uint64_t mb = 1024ULL * 1024ULL;
   const uint64_t gb = 1024ULL * 1024ULL * 1024ULL;
   if (bytes >= gb) {
      uint64_t hundredths = (bytes % gb) * 100ULL / gb;
      snprintf(out, capacity, "%llu.%02llu GB", (unsigned long long)(bytes / gb),
               (unsigned long long)hundredths);
   } else if (bytes >= mb) {
      snprintf(out, capacity, "%llu MB", (unsigned long long)(bytes / mb));
   } else {
      snprintf(out, capacity, "%llu KB", (unsigned long long)(bytes / 1024ULL));
   }
}

static uint64_t estimateFormatBytes(const StreamFormat *format, int durationSeconds)
{
   if (!format || durationSeconds <= 0) return 0;
   if (format->contentLength > 0) return format->contentLength;
   if (format->bitrate <= 0) return 0;
   // When the extractor has no exact content length, its advertised bitrate can
   // be a nominal/peak value. Use 90% as the expected average; the caller adds
   // a small aggregate safety allowance for mux/container overhead.
   return ((uint64_t)format->bitrate * (uint64_t)durationSeconds * 90ULL) / 800ULL;
}

static uint64_t estimateDownloadBytes(const StreamFormat *video, const StreamFormat *audio, int durationSeconds)
{
   if (!video || durationSeconds <= 0) return 0;
   uint64_t videoBytes = estimateFormatBytes(video, durationSeconds);
   uint64_t audioBytes = audio ? estimateFormatBytes(audio, durationSeconds) : 0;
   if (!videoBytes || (audio && !audioBytes)) return 0;
   uint64_t total = videoBytes + audioBytes;
   // A muxed format's bitrate already includes audio. Add a separate audio
   // stream only when the selected video format is video-only.
   return total + total * 5ULL / 100ULL;
}

int estimateDownloadSizeForVideo(const SearchResult *item, uint64_t *bytesOut)
{
   if (bytesOut) *bytesOut = 0;
   if (!item || !item->videoId[0] || !bytesOut) return -1;
   StreamInfo *info = (StreamInfo *)calloc(1, sizeof *info);
   const Extractor *extractor = findExtractor(item->videoId);
   if (!info || !extractor || extractor->extract(item->videoId, info, getContentRegionLanguageCode()) != 0 ||
       info->formatCount <= 0 || info->durationSeconds <= 0 || info->isLive) {
      freeStreamInfo(info);
      return -1;
   }
   int maxHeight = 0;
   switch (getDownloadResolution()) {
      case DOWNLOAD_RESOLUTION_480P: maxHeight = 480; break;
      case DOWNLOAD_RESOLUTION_720P: maxHeight = 720; break;
      case DOWNLOAD_RESOLUTION_1080P: maxHeight = 1080; break;
      default: break;
   }
   const char *language = getDownloadAudioLanguage();
   int preferSeparateAudio = language && strcmp(language, "original") != 0;
   const StreamFormat *video = pickDownloadVideo(info, maxHeight, preferSeparateAudio);
   const StreamFormat *audio = NULL;
   if (video && !video->hasAudio) {
      audio = pickDownloadAudio(info, language, getDownloadAutoDubEnabled());
      if (!audio && preferSeparateAudio) audio = pickDownloadAudio(info, "original", 0);
      if (!audio) video = pickDownloadMuxedVideo(info, maxHeight);
   }
   uint64_t estimate = video ? estimateDownloadBytes(video, audio, info->durationSeconds) : 0;
   freeStreamInfo(info);
   if (!estimate) return -1;
   *bytesOut = estimate;
   return 0;
}

static int buildDownloadPlaylistDeletePlan(const char *playlistId,
                                            char ids[][16], int capacity,
                                            uint64_t *bytesOut, int *videoCountOut)
{
   if (bytesOut) *bytesOut = 0;
   if (videoCountOut) *videoCountOut = 0;
   if (!playlistId || !playlistId[0] || !ids || capacity <= 0) return -1;
   SearchResults *videos = (SearchResults *)malloc(sizeof *videos);
   if (!videos) return -1;
   int count = getDownloadPlaylistVideos(playlistId, videos);
   if (count < 0) { free(videos); return -1; }
   if (markOtherDownloadPlaylistMembership(videos, playlistId) < 0) {
      free(videos);
      return -1;
   }
   int idCount = 0;
   for (int i = 0; i < videos->count && idCount < capacity; i++) {
      const char *id = videos->items[i].videoId;
      if (!id[0] || videos->items[i].isDownloadPlaylistVideo) continue;
      int duplicate = 0;
      for (int j = 0; j < idCount; j++) if (!strcmp(ids[j], id)) { duplicate = 1; break; }
      if (!duplicate) strCopy(ids[idCount++], 16, id);
   }
   free(videos);

   uint64_t total = 0;
   if (idCount > 0) {
      VfsDir dir;
      makeDir(DOWNLOAD_LIBRARY_DIR);
      if (openDir(DOWNLOAD_LIBRARY_DIR, &dir) != 0) return -1;
      char name[256], path[MAX_PATH_LEN];
      VfsEntryType type;
      int readResult, statFailed = 0;
      while ((readResult = readDir(&dir, name, sizeof name, &type)) > 0) {
         if (type != VFS_ENTRY_FILE) continue;
         for (int i = 0; i < idCount; i++) {
            size_t idLength = strlen(ids[i]);
            if (strncmp(name, ids[i], idLength) != 0 || name[idLength] != '.') continue;
            snprintf(path, sizeof path, "%s/%s", DOWNLOAD_LIBRARY_DIR, name);
            VfsStat stat;
            if (statPath(path, &stat) == 0 && !stat.isDir) total += stat.size;
            else statFailed = 1;
            break;
         }
      }
      closeDir(&dir);
      if (readResult < 0 || statFailed) return -1;
      const char *staging = getVideoStagingDir();
      if (staging && strcmp(staging, DOWNLOAD_LIBRARY_DIR) != 0) {
         for (int i = 0; i < idCount; i++) {
            snprintf(path, sizeof path, "%s/%s.mp4", staging, ids[i]);
            VfsStat stat;
            if (fileExists(path)) {
               if (statPath(path, &stat) == 0 && !stat.isDir) total += stat.size;
               else return -1;
            }
         }
      }
   }
   // Include the playlist's own serialized list and the exact index row that
   // saveDownloadPlaylistIndex removes. The video artifact scan above mirrors
   // removeDownloadArtifacts(), including sidecars and partial files.
   char metadataPath[MAX_PATH_LEN];
   snprintf(metadataPath, sizeof metadataPath, "%s/%s.txt", DOWNLOAD_PLAYLISTS_DIR, playlistId);
   VfsStat metadataStat;
   if (statPath(metadataPath, &metadataStat) == 0 && !metadataStat.isDir) total += metadataStat.size;
   else if (fileExists(metadataPath)) return -1;
   char indexBuffer[16384];
   int indexLength = readFile(DOWNLOAD_PLAYLIST_INDEX_PATH, indexBuffer, sizeof indexBuffer - 1);
   if (indexLength < 0 && fileExists(DOWNLOAD_PLAYLIST_INDEX_PATH)) return -1;
   if (indexLength > 0) {
      indexBuffer[indexLength] = 0;
      size_t idLength = strlen(playlistId);
      char *line = indexBuffer;
      while (*line) {
         char *lineEnd = strchr(line, '\n');
         size_t lineLength = lineEnd ? (size_t)(lineEnd - line) + 1 : strlen(line);
         if (strncmp(line, playlistId, idLength) == 0 && line[idLength] == '\t') {
            total += lineLength;
            break;
         }
         if (!lineEnd) break;
         line = lineEnd + 1;
      }
   }
   if (bytesOut) *bytesOut = total;
   if (videoCountOut) *videoCountOut = idCount;
   return idCount;
}

int getDownloadPlaylistDeleteInfo(const char *playlistId, uint64_t *bytesOut, int *videoCountOut)
{
   char (*ids)[16] = (char (*)[16])malloc(sizeof(char[16]) * DOWNLOAD_MANAGEMENT_MAX_ITEMS);
   if (!ids) return -1;
   int count = buildDownloadPlaylistDeletePlan(playlistId, ids, DOWNLOAD_MANAGEMENT_MAX_ITEMS,
                                               bytesOut, videoCountOut);
   free(ids);
   return count;
}

int deleteDownloadPlaylistAndVideos(const char *playlistId)
{
   char (*ids)[16] = (char (*)[16])malloc(sizeof(char[16]) * DOWNLOAD_MANAGEMENT_MAX_ITEMS);
   if (!ids) return -1;
   int count = buildDownloadPlaylistDeletePlan(playlistId, ids, DOWNLOAD_MANAGEMENT_MAX_ITEMS, NULL, NULL);
   if (count < 0) { free(ids); return -1; }
   const char **queue = (const char **)malloc(sizeof(char *) * (size_t)(count ? count : 1));
   if (!queue) { free(ids); return -1; }
   for (int i = 0; i < count; i++) queue[i] = ids[i];
   int queued = count > 0 ? queueDeleteManagedDownloads(queue, count) : 0;
   free(queue);
   if (count > 0 && queued != 0) { free(ids); return -1; }
   int result = deleteDownloadPlaylist(playlistId);
   free(ids);
   return result;
}

static int confirmDownloadSpace(uint64_t estimate)
{
   uint64_t freeBytes = 0, totalBytes = 0;
   makeDir(DOWNLOAD_LIBRARY_DIR);
   if (getFreeSpace(DOWNLOAD_LIBRARY_DIR, &freeBytes, &totalBytes) != 0) {
      logWarn("[dl] unable to query free space; allowing download without preflight\n");
      return 1;
   }
   dl.spaceEstimate = estimate;
   dl.spaceAvailable = freeBytes;
   dl.spaceDecision = -1;
   dl.spacePrompt = estimate > freeBytes ? 2 : (freeBytes - estimate < 1024ULL * 1024ULL * 1024ULL ? 1 : 0);
   if (!dl.spacePrompt) return 1;

   while (!downloadCancellationRequested() && dl.spaceDecision < 0) sleepMs(50);
   int accepted = dl.spaceDecision == 1;
   int cancelled = downloadCancellationRequested();
   dl.spacePrompt = 0;
   dl.spaceDecision = -1;
   if (cancelled) return -1;
   return accepted ? 1 : 0;
}

static void saveDownloadFailureMarker(const QueueItem *item)
{
   if (!item || !validDownloadId(item->videoId)) return;
   char path[MAX_PATH_LEN];
   snprintf(path, sizeof path, "%s/%s.failed", DOWNLOAD_LIBRARY_DIR, item->videoId);
   const char *title = item->title[0] ? item->title : item->videoId;
   writeFile(path, title, (uint64_t)strlen(title));
}

static void runOneDownload(const QueueItem *item)
{
   // Directory creation belongs to the download worker, never initDownloads().
   // makeDir may report "already exists" as a nonzero backend result, so do not
   // treat that return value as failure; the subsequent file operations report
   // whether the path is actually usable.
   makeDir(DOWNLOAD_LIBRARY_DIR);
   char finalPath[MAX_PATH_LEN] = "", partPath[MAX_PATH_LEN] = "";
   StreamInfo *info = (StreamInfo *)calloc(1, sizeof *info);
   const Extractor *extractor = findExtractor(item->videoId);
   int extractResult = (info && extractor) ? extractor->extract(item->videoId, info, getContentRegionLanguageCode()) : -1;
   if (downloadCancellationRequested()) goto cancelled;
   if (!info || !extractor || extractResult != 0 || info->formatCount == 0) {
      logError("[dl] resolve failed for %s\n", item->videoId);
      goto failed;
   }
   if (info->isLive) {
      logInfo("[dl] %s is currently LIVE, not downloadable\n", item->videoId);
      goto failed;
   }

   int maxHeight = 0;
   switch (getDownloadResolution()) {
      case DOWNLOAD_RESOLUTION_480P: maxHeight = 480; break;
      case DOWNLOAD_RESOLUTION_720P: maxHeight = 720; break;
      case DOWNLOAD_RESOLUTION_1080P: maxHeight = 1080; break;
      default: break;
   }
   const char *requestedAudioLanguage = item->playbackAudioOverride ?
      (item->audioTrackId[0] ? item->audioTrackId : "original") : getDownloadAudioLanguage();
   if (item->playbackAudioOverride) maxHeight = 0; // playback action always requests the highest available rendition
   const StreamFormat *video = pickDownloadVideo(info, maxHeight,
      requestedAudioLanguage && strcmp(requestedAudioLanguage, "original") != 0);
   if (!video) { logError("[dl] no downloadable video for %s\n", item->videoId); goto failed; }
   if (video->isLiveSegmented) { logInfo("[dl] %s is a live stream, not downloadable\n", item->videoId); goto failed; }

   int allowAutoDubbed = item->playbackAudioOverride ? 1 : getDownloadAutoDubEnabled();
   const StreamFormat *audio = NULL;
   char actualAudioLanguage[16] = "";
   if (!video->hasAudio) {
      audio = (item->playbackAudioOverride && strcmp(item->audioTrackId, "original") != 0) ?
         findDownloadAudioTrack(info, item->audioTrackId) :
         pickDownloadAudio(info, requestedAudioLanguage, allowAutoDubbed);
      if (!audio && requestedAudioLanguage && strcmp(requestedAudioLanguage, "original") != 0) {
         logInfo("[dl] requested audio %s unavailable for %s; falling back to original upload\n",
                 requestedAudioLanguage, item->videoId);
         audio = pickDownloadAudio(info, "original", 0);
      }
   }
   if (video->hasAudio && requestedAudioLanguage && strcmp(requestedAudioLanguage, "original") != 0)
      logInfo("[dl] requested audio %s unavailable as a separate stream for %s; using original muxed audio\n",
              requestedAudioLanguage, item->videoId);
   if (!video->hasAudio && !audio) {
      const StreamFormat *muxedFallback = pickDownloadMuxedVideo(info, maxHeight);
      if (muxedFallback) {
         logInfo("[dl] no separate original audio stream for %s; using muxed original upload\n", item->videoId);
         video = muxedFallback;
      }
   }
   if (audio) audioLanguageFromTrackId(audio->audioTrackId, actualAudioLanguage, sizeof actualAudioLanguage);
   if (!actualAudioLanguage[0]) {
      audioLanguageFromTrackId(video->audioTrackId, actualAudioLanguage, sizeof actualAudioLanguage);
      if (!actualAudioLanguage[0]) audioLanguageFromTrackId(info->defaultAudioTrackId, actualAudioLanguage, sizeof actualAudioLanguage);
   }

   uint64_t estimatedBytes = estimateDownloadBytes(video, audio, info->durationSeconds);
   if (estimatedBytes) {
      int spaceCheck = confirmDownloadSpace(estimatedBytes);
      if (spaceCheck < 0) goto cancelled;
      if (spaceCheck == 0) {
         logInfo("[dl] %s skipped by disk-space check (estimate=%llu free=%llu)\n", item->videoId,
                 (unsigned long long)estimatedBytes, (unsigned long long)dl.spaceAvailable);
         goto skipped;
      }
   }

   buildDownloadPath(finalPath, sizeof finalPath, item->videoId);
   snprintf(partPath, sizeof partPath, "%s.part", finalPath);
   logInfo("[dl] %s -> %s (video itag %d, audio itag %d, audio=%s)\n",
           item->videoId, finalPath, video->itag,
           audio ? audio->itag : (video->hasAudio ? video->itag : 0),
           actualAudioLanguage[0] ? actualAudioLanguage : "unknown");

   if (downloadCancellationRequested()) goto cancelled;
   int downloadedAudioRate = 0, downloadedAudioChannels = 0;
   if (remux(video->url, audio ? audio->url : NULL, partPath,
             &downloadedAudioRate, &downloadedAudioChannels) != 0) {
      if (downloadCancellationRequested()) goto cancelled;
      logError("[dl] %s remux failed\n", item->videoId);
      deleteFile(partPath);
      goto failed;
   }
   if (downloadCancellationRequested()) goto cancelled;
   if (renamePath(partPath, finalPath) != 0) {
      logError("[dl] %s rename failed\n", item->videoId);
      deleteFile(partPath);
      goto failed;
   }

   // Each post-remux stage can perform blocking I/O. Check between stages and
   // clean the complete ID namespace if cancellation was requested meanwhile.
   if (downloadCancellationRequested()) goto cancelled;
   char metadataViews[32], metadataPublished[24], metadataLikes[32];
   strCopy(metadataViews, sizeof metadataViews, info->viewCount);
   strCopy(metadataPublished, sizeof metadataPublished, info->publishedDate);
   strCopy(metadataLikes, sizeof metadataLikes, LOC(STR_OFFLINE));
   if (extractor->getVideoMetadata) {
      char fetchedViews[32] = "", fetchedPublished[24] = "", fetchedLikes[32] = "";
      if (extractor->getVideoMetadata(item->videoId, fetchedViews, sizeof fetchedViews,
                                      fetchedPublished, sizeof fetchedPublished,
                                      fetchedLikes, sizeof fetchedLikes) == 0) {
         if (fetchedViews[0]) strCopy(metadataViews, sizeof metadataViews, fetchedViews);
         if (fetchedPublished[0]) strCopy(metadataPublished, sizeof metadataPublished, fetchedPublished);
         if (fetchedLikes[0]) strCopy(metadataLikes, sizeof metadataLikes, fetchedLikes);
      }
   }
   if (downloadCancellationRequested()) goto cancelled;
   char resolvedChannelId[32];
   strCopy(resolvedChannelId, sizeof resolvedChannelId, item->channelId);
   if (!resolvedChannelId[0])
      getVideoChannelId(item->videoId, resolvedChannelId, sizeof resolvedChannelId);
   saveDownloadMetadata(finalPath, info, item->title, metadataPublished, metadataViews,
                        metadataLikes, resolvedChannelId);
   saveDownloadPlaybackInfo(finalPath, video, audio, actualAudioLanguage,
                            downloadedAudioRate, downloadedAudioChannels);
   if (downloadCancellationRequested()) goto cancelled;
   ChapterList downloadedChapters;
   if (fetchChapters(item->videoId, &downloadedChapters) > 0)
      saveDownloadChapters(item->videoId, &downloadedChapters);
   if (downloadCancellationRequested()) goto cancelled;
   saveDownloadThumbnail(finalPath, item->videoId);
   if (downloadCancellationRequested()) goto cancelled;
   const char *primaryLanguage = item->playbackSubtitleOverride ? actualAudioLanguage :
      (getDownloadPrimarySubtitlesEnabled() ? actualAudioLanguage : "");
   const char *secondaryLanguage = item->playbackSubtitleOverride ? item->activeSubtitleLanguage :
      getDownloadSecondarySubtitleLanguage();
   saveDownloadSubtitles(item->videoId, info, primaryLanguage, secondaryLanguage,
                         item->playbackSubtitleOverride);
   if (downloadCancellationRequested()) goto cancelled;

   // Lock establishes a commit point: once finalizing is set, the UI can no longer
   // accept cancellation and the export queue cannot race a cleanup request.
   lock(&dl.mutex);
   if (dl.cancelAll || dl.cancelActive) {
      unlock(&dl.mutex);
      goto cancelled;
   }
   dl.finalizing = 1;
   unlock(&dl.mutex);

   freeStreamInfo(info); info = NULL;
   char failurePath[MAX_PATH_LEN];
   snprintf(failurePath, sizeof failurePath, "%s/%s.failed", DOWNLOAD_LIBRARY_DIR, item->videoId);
   deleteFile(failurePath);
   logInfo("[dl] %s done\n", item->videoId);
   if (strcmp(DOWNLOAD_LIBRARY_DIR, getVideoStagingDir()) != 0) {
      char exportPath[MAX_PATH_LEN];
      uint8_t *copyBuffer = (uint8_t *)malloc(64 * 1024);
      snprintf(exportPath, sizeof exportPath, "%s/%s.mp4", getVideoStagingDir(), item->videoId);
      if (copyBuffer && copyFile(finalPath, exportPath, copyBuffer, 64 * 1024) == 0)
         queueVideoExport(exportPath, item->title);
      else
         logWarn("[dl] retained in library; xmb export copy failed for %s\n", item->videoId);
      free(copyBuffer);
   } else {
      queueVideoExport(finalPath, item->title);
   }
   __sync_add_and_fetch(&dl.completionSerial, 1);
   return;

cancelled:
   freeStreamInfo(info);
   if (partPath[0]) deleteFile(partPath);
   if (removeDownloadArtifacts(item->videoId) != 0)
      logError("[dl] cancellation cleanup incomplete for %s\n", item->videoId);
   removeVideoFromAllDownloadPlaylists(item->videoId);
   logInfo("[dl] %s cancelled\n", item->videoId);
   return;

skipped:
   freeStreamInfo(info);
   if (partPath[0]) deleteFile(partPath);
   return;

failed:
   freeStreamInfo(info);
   if (partPath[0]) deleteFile(partPath);
   saveDownloadFailureMarker(item);
   return;
}

// ---- worker + queue ----

// one persistent low-priority worker: drains the queue one item at a time, then parks until more arrive or
// the app exits. spawned lazily on the first enqueue and joined once in shutdownDownloads.
static void downloadWorker(uint64_t arg)
{
   (void)arg;
   for (;;) {
      QueueItem item;
      lock(&dl.mutex);
      if (dl.cancelAll) { dl.active = 0; unlock(&dl.mutex); break; }
      if (dl.count == 0) { dl.active = 0; unlock(&dl.mutex); sleepMs(100); continue; }
      item = dl.queue[0];
      for (int i = 1; i < dl.count; i++) dl.queue[i - 1] = dl.queue[i];
      dl.count--;
      dl.active = 1;
      dl.cancelActive = 0;
      dl.finalizing = 0;
      dl.percent = 0;
      strCopy(dl.activeTitle, sizeof dl.activeTitle, item.title);
      strCopy(dl.activeId, sizeof dl.activeId, item.videoId);
      unlock(&dl.mutex);

      runOneDownload(&item);
      lock(&dl.mutex);
      dl.active = 0;
      dl.cancelActive = 0;
      dl.finalizing = 0;
      dl.percent = 0;
      dl.activeId[0] = 0;
      dl.activeTitle[0] = 0;
      unlock(&dl.mutex);

      // Refresh the library only if the user has already opened it. Never start
      // extra HDD work in the background merely because the app has downloads.
      lock(&manager.mutex);
      if (manager.workerSpawned) {
         manager.refreshRequested = 1;
         manager.loading = 1;
      }
      unlock(&manager.mutex);
   }
   exitThread();
}

static void managerWorker(uint64_t arg);
static int ensureManagerWorker(void);

void requestDownloadManagementRefresh(void)
{
   if (!dl.initialized) return;
   lock(&manager.mutex);
   if (!manager.loading) {
      manager.refreshRequested = 1;
      manager.loading = 1;
      manager.scanError = 0;
   }
   unlock(&manager.mutex);
   ensureManagerWorker();
}

int getDownloadManagementItems(int category, int offset, DownloadManagementItem *out,
                               int capacity, int *total, int *loading)
{
   if (total) *total = 0;
   if (loading) *loading = 0;
   if (!dl.initialized || !out || capacity <= 0 || offset < 0) return 0;

   if (category == DOWNLOAD_MANAGEMENT_ONGOING) {
      int count = 0, written = 0;
      lock(&dl.mutex);
      count = (dl.active ? 1 : 0) + dl.count;
      if (total) *total = count;
      for (int i = offset; i < count && written < capacity; i++) {
         DownloadManagementItem *entry = &out[written++];
         memset(entry, 0, sizeof *entry);
         if (dl.active && i == 0) {
            strCopy(entry->videoId, sizeof entry->videoId, dl.activeId);
            strCopy(entry->title, sizeof entry->title, dl.activeTitle);
            entry->percent = dl.percent;
            entry->active = 1;
            entry->cancelling = dl.cancelActive;
            entry->finalizing = dl.finalizing;
         } else {
            int queueIndex = i - (dl.active ? 1 : 0);
            if (queueIndex >= 0 && queueIndex < dl.count) {
               strCopy(entry->videoId, sizeof entry->videoId, dl.queue[queueIndex].videoId);
               strCopy(entry->title, sizeof entry->title, dl.queue[queueIndex].title);
            }
         }
      }
      unlock(&dl.mutex);
      return written;
   }

   if (category != DOWNLOAD_MANAGEMENT_COMPLETED && category != DOWNLOAD_MANAGEMENT_FAILED)
      return 0;

   lock(&manager.mutex);
   DownloadManagementItem *items = category == DOWNLOAD_MANAGEMENT_COMPLETED ?
                                   manager.completed : manager.failed;
   int count = category == DOWNLOAD_MANAGEMENT_COMPLETED ?
               manager.completedCount : manager.failedCount;
   if (total) *total = count;
   if (loading) *loading = manager.loading ? 1 : (manager.scanError ? 2 : 0);
   int written = 0;
   for (int i = offset; i < count && written < capacity; i++)
      out[written++] = items[i];
   unlock(&manager.mutex);
   return written;
}

int getDownloadManagementIds(int category, char (*out)[16], int capacity)
{
   if (!dl.initialized || !out || capacity <= 0) return 0;
   int count = 0;
   if (category == DOWNLOAD_MANAGEMENT_ONGOING) {
      lock(&dl.mutex);
      if (dl.active && count < capacity) strCopy(out[count++], 16, dl.activeId);
      for (int i = 0; i < dl.count && count < capacity; i++)
         strCopy(out[count++], 16, dl.queue[i].videoId);
      unlock(&dl.mutex);
      return count;
   }
   if (category != DOWNLOAD_MANAGEMENT_COMPLETED && category != DOWNLOAD_MANAGEMENT_FAILED)
      return 0;
   lock(&manager.mutex);
   DownloadManagementItem *items = category == DOWNLOAD_MANAGEMENT_COMPLETED ?
                                   manager.completed : manager.failed;
   int available = category == DOWNLOAD_MANAGEMENT_COMPLETED ?
                   manager.completedCount : manager.failedCount;
   for (int i = 0; i < available && count < capacity; i++)
      strCopy(out[count++], 16, items[i].videoId);
   unlock(&manager.mutex);
   return count;
}

int queueDeleteManagedDownloads(const char *ids[], int count)
{
   if (!ids || count <= 0 || !dl.initialized) return -1;
   if (count > DOWNLOAD_MANAGEMENT_MAX_ITEMS) count = DOWNLOAD_MANAGEMENT_MAX_ITEMS;
   lock(&manager.mutex);
   if (manager.deleteCount > 0 || manager.deletingCount > 0) {
      unlock(&manager.mutex);
      return -1;
   }
   manager.deleteCount = 0;
   for (int i = 0; i < count; i++) {
      if (!ids[i] || !validDownloadId(ids[i])) continue;
      strCopy(manager.deleteIds[manager.deleteCount],
              sizeof manager.deleteIds[manager.deleteCount], ids[i]);
      manager.deleteCount++;
   }
   int queuedCount = manager.deleteCount;
   if (queuedCount > 0) manager.loading = 1;
   unlock(&manager.mutex);
   if (!queuedCount) return -1;
   if (ensureManagerWorker() != 0) {
      lock(&manager.mutex);
      manager.deleteCount = 0;
      manager.loading = 0;
      manager.scanError = 1;
      unlock(&manager.mutex);
      return -1;
   }
   return 0;
}

int getDownloadLibraryStats(uint64_t *usedBytes, uint64_t *freeBytes, int *ready)
{
   if (!dl.initialized) {
      if (usedBytes) *usedBytes = 0;
      if (freeBytes) *freeBytes = 0;
      if (ready) *ready = 0;
      return 0;
   }
   int available;
   lock(&manager.mutex);
   available = manager.statsReady;
   if (usedBytes) *usedBytes = manager.usedBytes;
   if (freeBytes) *freeBytes = manager.freeBytes;
   if (ready) *ready = available;
   unlock(&manager.mutex);
   return available;
}

int cancelManagedDownload(const char *videoId)
{
   if (!videoId || !videoId[0] || !dl.initialized) return 1;
   int result = 1;
   int removedQueuedItem = 0;
   lock(&dl.mutex);
   if (dl.active && strcmp(dl.activeId, videoId) == 0) {
      result = dl.finalizing ? -1 : 0;
      if (result == 0) dl.cancelActive = 1;
   } else {
      for (int i = 0; i < dl.count; i++) {
         if (strcmp(dl.queue[i].videoId, videoId) != 0) continue;
         for (int j = i + 1; j < dl.count; j++) dl.queue[j - 1] = dl.queue[j];
         dl.count--;
         removedQueuedItem = 1;
         result = 0;
         break;
      }
   }
   unlock(&dl.mutex);

   if (removedQueuedItem) {
      // Removing a queued playlist item also removes its Downloads playlist membership.
      // Do this after releasing dl.mutex to avoid nesting storage and queue locks.
      removeVideoFromAllDownloadPlaylists(videoId);
      // A queued ID may have hidden a legacy staged MP4 from the library scan.
      // Refresh after releasing dl.mutex; never nest the two manager/download locks.
      lock(&manager.mutex);
      if (manager.workerSpawned) {
         manager.refreshRequested = 1;
         manager.loading = 1;
      }
      unlock(&manager.mutex);
   }
   return result;
}

static int downloadIdDeleteReserved(const char *videoId)
{
   int reserved = 0;
   lock(&manager.mutex);
   for (int i = 0; i < manager.deletingCount; i++) {
      if (strcmp(manager.deletingIds[i], videoId) == 0) {
         reserved = 1;
         break;
      }
   }
   unlock(&manager.mutex);
   return reserved;
}

static void enqueueDownloadItem(const SearchResult *item, const char *audioTrackId,
                                const char *activeSubtitleLanguage, int playbackOverride,
                                int subtitleOverride)
{
   if (!dl.initialized || !item || !item->videoId[0]) return;

   int spawn = 0, duplicate = 0, full = 0, deleteReserved = 0;
   lock(&dl.mutex);
   // Lock order here is dl.mutex -> manager.mutex. The library worker never holds
   // manager.mutex while acquiring dl.mutex, so reservations cannot deadlock.
   deleteReserved = downloadIdDeleteReserved(item->videoId);
   if (dl.active && strcmp(dl.activeId, item->videoId) == 0) duplicate = 1;
   for (int i = 0; i < dl.count && !duplicate; i++)
      if (strcmp(dl.queue[i].videoId, item->videoId) == 0) duplicate = 1;

   if (!dl.cancelAll && !duplicate && !deleteReserved) {
      if (dl.count >= MAX_QUEUE) full = 1;
      else {
         QueueItem *queued = &dl.queue[dl.count];
         memset(queued, 0, sizeof *queued);
         strCopy(queued->videoId, sizeof queued->videoId, item->videoId);
         strCopy(queued->title, sizeof queued->title, item->title);
         strCopy(queued->channelId, sizeof queued->channelId, item->channelId);
         if (playbackOverride) {
            strCopy(queued->audioTrackId, sizeof queued->audioTrackId,
                    audioTrackId && audioTrackId[0] ? audioTrackId : "original");
            queued->playbackAudioOverride = 1;
            queued->playbackSubtitleOverride = subtitleOverride;
            if (subtitleOverride)
               strCopy(queued->activeSubtitleLanguage, sizeof queued->activeSubtitleLanguage,
                       activeSubtitleLanguage ? activeSubtitleLanguage : "");
         }
         dl.count++;
         if (!dl.workerSpawned) { dl.workerSpawned = 1; spawn = 1; }
      }
   }
   unlock(&dl.mutex);

   if (deleteReserved) logInfo("[dl] %s is being deleted, download skipped\n", item->videoId);
   else if (duplicate) logInfo("[dl] %s already queued or downloading, skipped\n", item->videoId);
   else if (full) logWarn("[dl] queue full, %s skipped\n", item->videoId);
   else if (!dl.cancelAll) {
      downloadToastShownAt = getTimeUs();
      setLabelText(&downloadToastLabel, LOC(STR_DOWNLOAD_STARTED));
   }

   if (spawn && spawnJoinableThread(&dl.worker, downloadWorker, 0, THREAD_PRIORITY_LOW, THREAD_STACK_SIZE_64KB, "yt-dl") != 0) {
      lock(&dl.mutex); dl.workerSpawned = 0; unlock(&dl.mutex);
      downloadToastShownAt = 0;
      setLabelText(&downloadToastLabel, "");
      logError("[dl] worker spawn failed\n");
   }
}

void enqueueDownload(const SearchResult *item)
{
   enqueueDownloadItem(item, NULL, NULL, 0, 0);
}

int enqueueDownloadBatch(const SearchResult *items, int count)
{
   if (!dl.initialized || !items || count <= 0) return 0;
   int spawn = 0, added = 0, full = 0;
   lock(&dl.mutex);
   for (int n = 0; n < count && !dl.cancelAll; n++) {
      const SearchResult *item = &items[n];
      if (!item->videoId[0]) continue;
      int duplicate = dl.active && strcmp(dl.activeId, item->videoId) == 0;
      for (int i = 0; i < dl.count && !duplicate; i++)
         if (strcmp(dl.queue[i].videoId, item->videoId) == 0) duplicate = 1;
      if (duplicate || downloadIdDeleteReserved(item->videoId)) continue;
      if (dl.count >= MAX_QUEUE) { full = 1; break; }
      QueueItem *queued = &dl.queue[dl.count++];
      memset(queued, 0, sizeof *queued);
      strCopy(queued->videoId, sizeof queued->videoId, item->videoId);
      strCopy(queued->title, sizeof queued->title, item->title);
      strCopy(queued->channelId, sizeof queued->channelId, item->channelId);
      added++;
   }
   if (added && !dl.workerSpawned) { dl.workerSpawned = 1; spawn = 1; }
   unlock(&dl.mutex);

   if (added) {
      logInfo("[dl] queued playlist batch: %d item(s)%s\n", added, full ? " (queue reached capacity)" : "");
   } else if (full) {
      logWarn("[dl] playlist batch skipped: queue full\n");
   }
   if (spawn && spawnJoinableThread(&dl.worker, downloadWorker, 0, THREAD_PRIORITY_LOW,
                                    THREAD_STACK_SIZE_64KB, "yt-dl") != 0) {
      lock(&dl.mutex); dl.workerSpawned = 0; unlock(&dl.mutex);
      logError("[dl] worker spawn failed for playlist batch\n");
      return -1;
   }
   return full && !added ? -2 : added;
}

void enqueuePlaybackDownload(const SearchResult *item, const char *audioTrackId,
                             const char *activeSubtitleLanguage)
{
   enqueueDownloadItem(item, audioTrackId, activeSubtitleLanguage, 1,
                       activeSubtitleLanguage && activeSubtitleLanguage[0]);
}

// ---- overlay ----

// Clip by UTF-8 code points, reserving three of the 15 visible characters for "...".
static int clipDisplayTitleLimit(char *out, int cap, const char *title, int maxChars)
{
   const unsigned char *p = (const unsigned char *)title;
   int chars = 0;
   if (maxChars < 1) maxChars = 1;
   while (*p && chars < maxChars) {
      unsigned char c = *p;
      p += (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : ((c & 0xF8) == 0xF0) ? 4 : 1;
      chars++;
   }
   if (!*p) { strCopy(out, cap, title); return 0; }

   p = (const unsigned char *)title;
   int keepChars = maxChars > 3 ? maxChars - 3 : 1;
   for (int i = 0; i < keepChars && *p; i++) {
      unsigned char c = *p;
      p += (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : ((c & 0xF8) == 0xF0) ? 4 : 1;
   }
   int bytes = (int)(p - (const unsigned char *)title);
   if (bytes > cap - 4) bytes = cap - 4;
   if (bytes < 0) bytes = 0;
   memcpy(out, title, bytes);
   out[bytes] = 0;
   return 1;
}

int consumeDownloadCompletion(void)
{
   if (!dl.initialized) return 0;
   unsigned int serial = dl.completionSerial;
   if (serial == consumedCompletionSerial) return 0;
   consumedCompletionSerial = serial;
   return 1;
}

int isDownloadSpacePromptOpen(void) { return dl.initialized && dl.spacePrompt != 0; }

void updateDownloadOverlay(void)
{
   if (!dl.initialized) return;
   /* The worker pauses at preflight until the user explicitly confirms or dismisses the warning. */
   if (dl.spacePrompt) {
      if (isPadButtonPressed(PAD_BTN_CROSS)) dl.spaceDecision = (dl.spacePrompt == 1) ? 1 : 0;
      else if (isPadButtonPressed(PAD_BTN_CIRCLE)) dl.spaceDecision = 0;
      char estimateText[32], freeText[32], message[192];
      formatEstimatedSpace(dl.spaceEstimate, estimateText, sizeof estimateText);
      formatEstimatedSpace(dl.spaceAvailable, freeText, sizeof freeText);
      if (dl.spacePrompt == 2)
         snprintf(message, sizeof message, LOC(STR_NOT_ENOUGH_FREE_SPACE), estimateText, freeText);
      else
         snprintf(message, sizeof message, LOC(STR_DOWNLOAD_LOW_SPACE_WARNING), estimateText, freeText);
      setLabelText(&downloadToastLabel, message);
      return;
   }
   /* Completions while browsing should not produce a stale toast on a later playback. */
   consumedCompletionSerial = dl.completionSerial;
   if (!dl.active) return;
   // The sidebar badge is formatted lazily by drawDownloadOverlay().
   // This keeps title fitting and texture work out of the per-frame update path.
}

static int downloadsThemeIsDark(void)
{
   uint32_t color = activeTheme->appBg;
   int r = (color >> 16) & 0xFF;
   int g = (color >> 8) & 0xFF;
   int b = color & 0xFF;
   return (r * 299 + g * 587 + b * 114) / 1000 < 128;
}

static uint32_t downloadNotificationBackground(int largePanel)
{
   if (downloadsThemeIsDark())
      return largePanel ? activeTheme->appBg : activeTheme->badgeFill;
   return 0xFFFFFFFF;
}

void drawDownloadOverlay(int screenWidth)
{
   static char cachedTitle[sizeof dl.activeTitle];
   static int cachedPercent = -1;
   static int cachedQueue = -1;
   static int cachedWidth = -1;
   static int cachedAvailable = -1;
   static float cachedUiScale = -1.0f;

   if (!dl.initialized) return;
   if (dl.active) {
      // Keep the notification anchored to the screen's right edge. Limit its
      // width to the right half so long titles truncate instead of crossing
      // the screen center. This is independent of sidebar animation state.
      int right = screenWidth - 12;
      int available = right - screenWidth / 2;
      float baseScale = getGfxUiScaleFactor();
      if (baseScale < 1.0f) baseScale = 1.0f;
      if (available >= 52) {
         int changed = cachedPercent != dl.percent || cachedQueue != dl.count ||
                       cachedWidth != screenWidth || cachedAvailable != available ||
                       cachedUiScale != baseScale || strcmp(cachedTitle, dl.activeTitle) != 0;
         if (changed) {
            char clipped[sizeof dl.activeTitle];
            char text[128];
            int queued = dl.count, bestChars = 0, fitted = 0;
            // Keep the font size stable and truncate only the title. The badge
            // never starts left of screen center and remains right-aligned.
            setLabelFixedRenderScale(&overlayLabel, baseScale, 0);
            int low = 1, high = 64, charsBest = 0;
            while (low <= high) {
               int chars = (low + high) / 2;
               int truncated = clipDisplayTitleLimit(clipped, sizeof clipped, dl.activeTitle, chars);
               if (queued > 0)
                  snprintf(text, sizeof text, LOC(STR_DOWNLOADING_PROGRESS_QUEUED), clipped, truncated ? "..." : "", dl.percent, queued);
               else
                  snprintf(text, sizeof text, LOC(STR_DOWNLOADING_PROGRESS), clipped, truncated ? "..." : "", dl.percent);
               setLabelText(&overlayLabel, text);
               if (overlayLabel.tt.tex.w + 12 <= available) { charsBest = chars; low = chars + 1; }
               else high = chars - 1;
            }
            if (charsBest > 0) { fitted = 1; bestChars = charsBest; }
            if (!fitted) {
               char compact[32];
               snprintf(compact, sizeof compact, LOC(STR_DOWNLOAD_PROGRESS_COMPACT), dl.percent);
               setLabelText(&overlayLabel, compact);
               if (overlayLabel.tt.tex.w + 12 > available) setLabelText(&overlayLabel, LOC(STR_DL_ABBREVIATION));
            } else {
               int truncated = clipDisplayTitleLimit(clipped, sizeof clipped, dl.activeTitle, bestChars);
               if (queued > 0)
                  snprintf(text, sizeof text, LOC(STR_DOWNLOADING_PROGRESS_QUEUED), clipped, truncated ? "..." : "", dl.percent, queued);
               else
                  snprintf(text, sizeof text, LOC(STR_DOWNLOADING_PROGRESS), clipped, truncated ? "..." : "", dl.percent);
               setLabelText(&overlayLabel, text);
            }
            strCopy(cachedTitle, sizeof cachedTitle, dl.activeTitle);
            cachedPercent = dl.percent;
            cachedQueue = dl.count;
            cachedWidth = screenWidth;
            cachedAvailable = available;
            cachedUiScale = baseScale;
         }
         if (overlayLabel.tt.tex.w > 0) {
            setLabelColor(&overlayLabel, downloadsThemeIsDark() ? 0xFFFFFFFF : 0xFF000000);
            int badgeW = overlayLabel.tt.tex.w + 12;
            int badgeH = overlayLabel.tt.tex.h + 8;
            int x = right - badgeW;
            fillGfxRectangle(x, 6, badgeW, badgeH, activeTheme->badgeFill);
            drawLabelAt(&overlayLabel, x + 6, 10);
         }
      }
   }
   if (dl.spacePrompt && downloadToastLabel.tt.tex.w > 0) {
      setLabelColor(&downloadToastLabel, activeTheme->textPrimary);
      refreshLabelScale(&downloadToastLabel);
      int panelW = downloadToastLabel.tt.tex.w + 48;
      int panelH = downloadToastLabel.tt.tex.h + 40;
      int x = (screenWidth - panelW) / 2;
      int y = (getGfxScreenHeight() - panelH) / 2;
      fillGfxRoundedRectangleFixed(x, y, panelW, panelH, 12,
                                   downloadNotificationBackground(1));
      drawLabelAt(&downloadToastLabel, x + 24, y + 20);
      return;
   }
   if (downloadToastShownAt && getTimeUs() - downloadToastShownAt < DOWNLOAD_TOAST_US &&
       downloadToastLabel.tt.tex.w > 0) {
      setLabelColor(&downloadToastLabel, activeTheme->textPrimary);
      refreshLabelScale(&downloadToastLabel);
      int x = (screenWidth - downloadToastLabel.tt.tex.w) / 2;
      int y = (getGfxScreenHeight() - downloadToastLabel.tt.tex.h) / 2;
      fillGfxRoundedRectangleFixed(x - 20, y - 12,
                                   downloadToastLabel.tt.tex.w + 40, downloadToastLabel.tt.tex.h + 24,
                                   10, downloadNotificationBackground(0));
      drawLabelAt(&downloadToastLabel, x, y);
   }
}

// ---- lifecycle ----

static int downloadIdBusy(const char *videoId);

static int migrateStagedDownloads(void)
{
   const char *staging = getVideoStagingDir();
   if (!staging || !staging[0] || strcmp(staging, DOWNLOAD_LIBRARY_DIR) == 0) return 1;
   VfsDir dir;
   if (openDir(staging, &dir) != 0) return 0;
   uint8_t *buffer = (uint8_t *)malloc(64 * 1024);
   if (!buffer) { closeDir(&dir); return 0; }
   char name[256], source[MAX_PATH_LEN], destination[MAX_PATH_LEN];
   VfsEntryType type;
   int readResult = 0;
   int deferred = 0;
   while (!manager.stop && (readResult = readDir(&dir, name, sizeof name, &type)) > 0) {
      if (type != VFS_ENTRY_FILE || strlen(name) != 15 || strcmp(name + 11, ".mp4") != 0) {
         sleepMs(2);
         continue;
      }
      name[11] = 0;
      if (!validDownloadId(name)) continue;
      if (downloadIdBusy(name)) { deferred = 1; continue; }
      snprintf(source, sizeof source, "%s/%s.mp4", staging, name);
      snprintf(destination, sizeof destination, "%s/%s.mp4", DOWNLOAD_LIBRARY_DIR, name);
      if (!fileExists(destination)) {
         char temporary[MAX_PATH_LEN];
         snprintf(temporary, sizeof temporary, "%s/%s.migrate", DOWNLOAD_LIBRARY_DIR, name);
         deleteFile(temporary);
         if (copyFile(source, temporary, buffer, 64 * 1024) == 0 &&
             renamePath(temporary, destination) == 0) {
            const char *extensions[] = { ".meta", ".jpg", ".avmeta" };
            for (int i = 0; i < 3; i++) {
               snprintf(source, sizeof source, "%s/%s%s", staging, name, extensions[i]);
               snprintf(destination, sizeof destination, "%s/%s%s", DOWNLOAD_LIBRARY_DIR, name, extensions[i]);
               if (fileExists(source) && !fileExists(destination))
                  copyFile(source, destination, buffer, 64 * 1024);
            }
            logInfo("[dl] migrated existing download %s into library\n", name);
         } else {
            deleteFile(temporary);
         }
      }
      // Large MP4 copies are intentionally paced on this background worker.
      sleepMs(5);
   }
   free(buffer);
   closeDir(&dir);
   return !manager.stop && readResult == 0 && !deferred;
}

typedef struct {
   char videoId[16];
   int hasMp4;
   int hasMetadata;
   int hasFailureMarker;
   uint64_t modifiedAt;
} DownloadScanRecord;

static int managerScanCancelled(void) { return manager.stop; }

static int managerRecordIndex(DownloadScanRecord *records, int count, const char *id)
{
   for (int i = 0; i < count; i++)
      if (strcmp(records[i].videoId, id) == 0) return i;
   return -1;
}

static int compareManagerItems(const void *left, const void *right)
{
   const DownloadManagementItem *a = (const DownloadManagementItem *)left;
   const DownloadManagementItem *b = (const DownloadManagementItem *)right;
   if (a->modifiedAt < b->modifiedAt) return 1;
   if (a->modifiedAt > b->modifiedAt) return -1;
   return compareDownloadText(a->title, b->title);
}

static int downloadIdBusy(const char *videoId)
{
   int busy = 0;
   lock(&dl.mutex);
   if (dl.active && strcmp(dl.activeId, videoId) == 0) busy = 1;
   for (int i = 0; i < dl.count && !busy; i++)
      if (strcmp(dl.queue[i].videoId, videoId) == 0) busy = 1;
   unlock(&dl.mutex);
   return busy;
}

static int reserveDownloadDelete(const char *videoId)
{
   int reserved = 0;
   lock(&manager.mutex);
   if (manager.deletingCount < DOWNLOAD_MANAGEMENT_MAX_ITEMS) {
      int exists = 0;
      for (int i = 0; i < manager.deletingCount; i++)
         if (strcmp(manager.deletingIds[i], videoId) == 0) { exists = 1; break; }
      if (!exists) {
         strCopy(manager.deletingIds[manager.deletingCount], 16, videoId);
         manager.deletingCount++;
         reserved = 1;
      }
   }
   unlock(&manager.mutex);
   return reserved;
}

static void releaseDownloadDelete(const char *videoId)
{
   lock(&manager.mutex);
   for (int i = 0; i < manager.deletingCount; i++) {
      if (strcmp(manager.deletingIds[i], videoId) != 0) continue;
      for (int j = i + 1; j < manager.deletingCount; j++)
         strCopy(manager.deletingIds[j - 1], 16, manager.deletingIds[j]);
      manager.deletingCount--;
      break;
   }
   unlock(&manager.mutex);
}

static void scanDownloadLibrary(void)
{
   DownloadScanRecord *records = (DownloadScanRecord *)calloc(
      DOWNLOAD_MANAGEMENT_MAX_ITEMS, sizeof(DownloadScanRecord));
   DownloadManagementItem *completed = (DownloadManagementItem *)calloc(
      DOWNLOAD_MANAGEMENT_MAX_ITEMS, sizeof(DownloadManagementItem));
   DownloadManagementItem *failed = (DownloadManagementItem *)calloc(
      DOWNLOAD_MANAGEMENT_MAX_ITEMS, sizeof(DownloadManagementItem));
   if (!records || !completed || !failed) {
      free(records); free(completed); free(failed);
      lock(&manager.mutex);
      manager.loading = manager.refreshRequested || manager.deleteCount > 0;
      manager.scanError = !manager.loading;
      unlock(&manager.mutex);
      logWarn("[dl-manager] scan skipped: out of memory\n");
      return;
   }

   int recordCount = 0, completedCount = 0, failedCount = 0;
   VfsDir dir;
   makeDir(DOWNLOAD_LIBRARY_DIR);
   if (openDir(DOWNLOAD_LIBRARY_DIR, &dir) != 0) {
      free(records); free(completed); free(failed);
      lock(&manager.mutex);
      manager.loading = manager.refreshRequested || manager.deleteCount > 0;
      manager.scanError = !manager.loading;
      unlock(&manager.mutex);
      logWarn("[dl-manager] library directory is unavailable\n");
      return;
   }
   {
      char name[256], path[MAX_PATH_LEN];
      VfsEntryType type;
      int readResult;
      int scannedEntries = 0;
      while (!manager.stop && (readResult = readDir(&dir, name, sizeof name, &type)) > 0) {
         if ((++scannedEntries & 7) == 0) yieldThread();
         if (type != VFS_ENTRY_FILE) continue;
         size_t length = strlen(name);
         if (length < 15 || name[11] != '.') continue;
         char id[16];
         memcpy(id, name, 11); id[11] = 0;
         if (!validDownloadId(id)) continue;
         const char *extension = name + 11;
         if (strcmp(extension, ".mp4") != 0 && strcmp(extension, ".meta") != 0 &&
             strcmp(extension, ".failed") != 0) continue;

         int index = managerRecordIndex(records, recordCount, id);
         if (index < 0) {
            if (recordCount >= DOWNLOAD_MANAGEMENT_MAX_ITEMS) continue;
            index = recordCount++;
            strCopy(records[index].videoId, sizeof records[index].videoId, id);
         }
         if (strcmp(extension, ".mp4") == 0) {
            records[index].hasMp4 = 1;
            snprintf(path, sizeof path, "%s/%s", DOWNLOAD_LIBRARY_DIR, name);
            VfsStat stat;
            if (statPath(path, &stat) == 0) {
               records[index].modifiedAt = stat.mtime;
               if (stat.size == 0) {
                  records[index].hasMp4 = 0;
                  records[index].hasFailureMarker = 1;
               }
            }
         } else if (strcmp(extension, ".meta") == 0) {
            records[index].hasMetadata = 1;
            snprintf(path, sizeof path, "%s/%s", DOWNLOAD_LIBRARY_DIR, name);
            VfsStat stat;
            if (statPath(path, &stat) == 0 && stat.mtime > records[index].modifiedAt)
               records[index].modifiedAt = stat.mtime;
         } else {
            records[index].hasFailureMarker = 1;
            snprintf(path, sizeof path, "%s/%s", DOWNLOAD_LIBRARY_DIR, name);
            VfsStat stat;
            if (statPath(path, &stat) == 0 && stat.mtime > records[index].modifiedAt)
               records[index].modifiedAt = stat.mtime;
         }
      }
      closeDir(&dir);
   }

   for (int i = 0; i < recordCount && !manager.stop; i++) {
      DownloadScanRecord *record = &records[i];
      // Hide IDs currently active/queued so stale sidecars cannot appear as Failed
      // while a retry is in progress, and so a re-download is not duplicated.
      if (downloadIdBusy(record->videoId)) continue;
      DownloadManagementItem *entry;
      char videoPath[MAX_PATH_LEN], sidecar[MAX_PATH_LEN];
      snprintf(videoPath, sizeof videoPath, "%s/%s.mp4", DOWNLOAD_LIBRARY_DIR, record->videoId);
      if (record->hasMp4) {
         if (completedCount >= DOWNLOAD_MANAGEMENT_MAX_ITEMS) continue;
         entry = &completed[completedCount++];
      } else if (record->hasMetadata || record->hasFailureMarker) {
         if (failedCount >= DOWNLOAD_MANAGEMENT_MAX_ITEMS) continue;
         entry = &failed[failedCount++];
      } else continue;

      memset(entry, 0, sizeof *entry);
      strCopy(entry->videoId, sizeof entry->videoId, record->videoId);
      strCopy(entry->title, sizeof entry->title, record->videoId);
      entry->modifiedAt = record->modifiedAt;
      entry->failed = !record->hasMp4;

      if (record->hasMetadata) {
         char author[256], description[16384], published[24], views[32], likes[32];
         loadDownloadedMetadata(videoPath, entry->title, sizeof entry->title,
                                author, sizeof author, description, sizeof description,
                                published, sizeof published, views, sizeof views, likes, sizeof likes);
      } else if (!record->hasMp4 && record->hasFailureMarker) {
         snprintf(sidecar, sizeof sidecar, "%s/%s.failed", DOWNLOAD_LIBRARY_DIR, record->videoId);
         char reason[DOWNLOAD_MANAGEMENT_TITLE_LEN];
         int length = readFile(sidecar, reason, sizeof reason - 1);
         if (length > 0) {
            reason[length] = 0;
            char *newline = strpbrk(reason, "\r\n");
            if (newline) *newline = 0;
            if (reason[0]) strCopy(entry->title, sizeof entry->title, reason);
         }
      }
   }

   if (!manager.stop) {
      qsort(completed, completedCount, sizeof completed[0], compareManagerItems);
      qsort(failed, failedCount, sizeof failed[0], compareManagerItems);

      // measureTree can recurse and touch every file. Keep it on this low-priority
      // worker; never move it into updateHome(), drawHome(), or initDownloads().
      uint64_t used = measureTree(DOWNLOAD_LIBRARY_DIR, managerScanCancelled);
      uint64_t freeBytes = 0;
      getFreeSpace("/dev_hdd0", &freeBytes, NULL);

      lock(&manager.mutex);
      memcpy(manager.completed, completed, sizeof(completed[0]) * completedCount);
      memcpy(manager.failed, failed, sizeof(failed[0]) * failedCount);
      manager.completedCount = completedCount;
      manager.failedCount = failedCount;
      manager.usedBytes = used;
      manager.freeBytes = freeBytes;
      manager.statsReady = !manager.stop;
      manager.loading = manager.refreshRequested || manager.deleteCount > 0;
      manager.scanError = 0;
      unlock(&manager.mutex);
      __sync_add_and_fetch(&dl.completionSerial, 1);
   }

   free(records);
   free(completed);
   free(failed);
}

static int ensureManagerWorker(void)
{
   int spawn = 0;
   lock(&manager.mutex);
   if (!manager.workerSpawned && !manager.stop) {
      manager.workerSpawned = 1;
      spawn = 1;
   }
   unlock(&manager.mutex);
   if (!spawn) return 0;

   if (spawnJoinableThread(&manager.worker, managerWorker, 0, THREAD_PRIORITY_LOW,
                           THREAD_STACK_SIZE_64KB, "dl-library") != 0) {
      lock(&manager.mutex);
      manager.workerSpawned = 0;
      manager.loading = manager.refreshRequested || manager.deleteCount > 0;
      manager.scanError = 1;
      unlock(&manager.mutex);
      logError("[dl-manager] worker spawn failed\n");
      return -1;
   }
   return 0;
}

static void managerWorker(uint64_t arg)
{
   (void)arg;
   for (;;) {
      if (manager.stop) break;
      int refresh = 0, deleteCount = 0;
      char deleteIds[DOWNLOAD_MANAGEMENT_MAX_ITEMS][16];

      lock(&manager.mutex);
      refresh = manager.refreshRequested;
      manager.refreshRequested = 0;
      deleteCount = manager.deleteCount;
      if (refresh || deleteCount > 0) manager.loading = 1;
      if (deleteCount > 0) {
         memcpy(deleteIds, manager.deleteIds, sizeof(char[16]) * deleteCount);
         manager.deleteCount = 0;
      }
      unlock(&manager.mutex);

      if (!refresh && deleteCount == 0) {
         sleepMs(100);
         continue;
      }
      if (!manager.migrationDone) {
         // Legacy XMB-staging migration can copy large MP4s. It is intentionally
         // deferred until the first explicit library refresh, never app startup.
         makeDir(DOWNLOAD_LIBRARY_DIR);
         manager.migrationDone = migrateStagedDownloads();
      }

      for (int i = 0; i < deleteCount && !manager.stop; i++) {
         if (reserveDownloadDelete(deleteIds[i])) {
            // A playlist can be deleted while one of its videos is queued or active.
            // Cancel that ID first, then wait for the writer to release its files before
            // removing the MP4 and sidecars; otherwise the manager could silently skip it.
            while (!manager.stop && downloadIdBusy(deleteIds[i])) {
               if (cancelManagedDownload(deleteIds[i]) != 0) sleepMs(50);
            }
            if (!manager.stop && removeDownloadArtifacts(deleteIds[i]) != 0)
               logWarn("[dl-manager] could not delete %s\\n", deleteIds[i]);
            releaseDownloadDelete(deleteIds[i]);
         }
         if ((i & 3) == 3) sleepMs(10);
      }

      if (refresh || deleteCount > 0) scanDownloadLibrary();
   }
   exitThread();
}

void initDownloads(void)
{
   // STARTUP SAFETY:
   // This function runs on the app's initialization path. Keep it strictly bounded:
   // initialize memory, locks and UI labels only. Never mkdir/openDir/readDir/stat,
   // inspect metadata, measureTree, migrate/copy MP4s, spawn-and-wait, or join a
   // worker here. HDD readiness and library size are not guaranteed during startup.
   // Library work is requested lazily by the Downloads screen and performed by the
   // low-priority manager worker. This prevents a slow HDD / large library from
   // delaying the first frame or making the PS3 appear hard-locked.
   memset(&dl, 0, sizeof dl);
   memset(&manager, 0, sizeof manager);
   if (createLock(&dl.mutex) != 0) {
      logError("[dl] could not create download mutex; downloads disabled\n");
      return;
   }
   if (createLock(&manager.mutex) != 0) {
      destroyLock(&dl.mutex);
      logError("[dl] could not create manager mutex; downloads disabled\n");
      return;
   }
   uiFont = openSystemFont(FONT_POP);
   initLabel(&overlayLabel, &uiFont, 0, 0, AUTO, AUTO, OVERLAY_TEXT_SIZE, activeTheme->textPrimary, TEXT_NOWRAP, "");
   initLabel(&downloadToastLabel, &uiFont, 0, 0, 1200, AUTO, 23, activeTheme->textPrimary, TEXT_WRAP, "");
   downloadToastShownAt = 0;
   setLabelScaleWithUi(&overlayLabel, 1);
   setLabelScaleWithUi(&downloadToastLabel, 1);
   consumedCompletionSerial = 0;
   dl.initialized = 1;
}

void shutdownDownloads(void)
{
   if (!dl.initialized) return;
   // Stop background workers before destroying their locks or cache storage.
   // The library worker is lazy and may never have been created in this session.
   dl.cancelAll = 1;
   manager.stop = 1;
   if (dl.workerSpawned) joinThread(dl.worker);
   if (manager.workerSpawned) joinThread(manager.worker);
   dl.count = 0;
   finishGfx();
   freeLabel(&overlayLabel);
   freeLabel(&downloadToastLabel);
   closeFont(&uiFont);
   destroyLock(&manager.mutex);
   destroyLock(&dl.mutex);
   dl.initialized = 0;
}
