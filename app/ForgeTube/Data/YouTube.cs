using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using ForgeTube.Util;

namespace ForgeTube.Data
{
    public class VideoItem
    {
        public string Id, Title, Channel, ChannelAvatar, Duration, Views, Published, Thumbnail;
        public bool Live;
        public int WatchedPercent;   // account progress reported by YouTube (0 when unknown)
        // Playlist / mix card: plays Id within PlaylistId. Videos of a playlist keep Kind "video" + PlaylistId.
        public string PlaylistId = "";
        public string Kind = "video";   // video | playlist | mix
        public bool IsList => Kind == "playlist" || Kind == "mix";
    }

    public class SkipSegment
    {
        public string Category;
        public long StartMs, EndMs;
        public bool Done;   // skipped once (or passed): never re-triggered
    }

    public class VideoChapter
    {
        public long StartMs;
        public string Title = "";
    }

    // One entry of the quality panel: the format a height cap selects.
    public class VideoQuality
    {
        public int Width, Height, Fps, FpsNum, FpsDen;
        public string Codec;   // avc1 | vp9 | av01
        public long Bitrate;
        public bool Hdr;
        public string HdrMode; // HDR10 | HLG | None
    }

    public class AudioTrack
    {
        public string Id, Name;
        public bool Default, Original, AutoDubbed, Descriptive;
    }

    public class CaptionTrack
    {
        public string Url, Lang, Name;
        public bool Auto, Translatable;
    }

    public class CaptionCue
    {
        public long StartMs, EndMs;
        public string Text;
    }

    // What the core resolved for the playing video: formats, audio languages, subtitles, details.
    public class PlaybackInfo
    {
        public List<VideoQuality> Qualities = new List<VideoQuality>();   // highest first
        public VideoQuality Current;
        public bool Live;
        public string Client = "", Container = "";
        public bool ContainerHdr;
        public int ColorPrimaries, ColorTransfer, ColorBits, ColorRange;
        public string Title = "", Description = "", Views = "", ChannelId = "", StoryboardSpec = "";
        public List<AudioTrack> AudioTracks = new List<AudioTrack>();     // empty: single-language video
        public string AudioTrack = "";                                    // playing track id
        public string AudioCodec = "";                                    // e.g. mp4a.40.2, opus
        public long AudioBitrate;
        public List<CaptionTrack> Captions = new List<CaptionTrack>();
        public Dictionary<string, string> Translations = new Dictionary<string, string>();  // code -> name
    }

    public class ChannelBadge
    {
        public string Id = "", Name = "", Avatar = "", Subscribers = "";
    }

    public class ChannelAbout
    {
        public string Name = "", Description = "", JoinedDate = "", ViewCount = "", Subscribers = "";
        public string Error;
    }

    // Watch-page details and the account's state for the playing video.
    public class VideoDetails
    {
        public string ChannelId = "", Channel = "", ChannelAvatar = "", Subscribers = "", Date = "";
        public string LikeCount = "";              // display count ("12K"), empty when unavailable
        public int Subscribed = -1;                // 1 / 0 / -1 unknown
        public List<VideoChapter> Chapters = new List<VideoChapter>();
        public List<ChannelBadge> Channels = new List<ChannelBadge>();
        public string Error;
    }

    // A top-level comment (texts as YouTube displays them).
    public class Comment
    {
        public string Id = "", Author = "", Avatar = "", Text = "", Published = "", Likes = "", Replies = "", ReplyToken = "";
        public bool Pinned, Creator, Liked, Disliked;
    }

    // A page of comments; the first one also carries the header (count, sort tokens, posting params).
    public class CommentPage
    {
        public List<Comment> Items = new List<Comment>();
        public string Continuation = "", Count = "", SortTop = "", SortNewest = "", CreateParams = "";
        public bool Disabled;
        public string Error;
    }

    public class AccountInfo
    {
        public string Name, Handle, Photo, Error;
    }

    // One signed-in account for the profile picker / switcher.
    public class ProfileAccount
    {
        public string Id, Name, Handle, Photo;
        public bool Active;
    }

    // Why a video could not start (see omega_player_last_error).
    public class PlayError
    {
        public string Kind = "other";   // login | age | upcoming | unplayable | unavailable | rate_limited | http | network | formats | player | other
        public string Status = "";      // YouTube's playabilityStatus or "HTTP_<code>"
        public string Reason = "";      // YouTube's own message, in the app language
        public string Detail = "";      // technical error
        public bool SignedIn;
    }

    public class FeedPage
    {
        public List<VideoItem> Items = new List<VideoItem>();
        public List<VideoItem> Highlights = new List<VideoItem>();  // subscriptions: YouTube's "most relevant" shelf
        public string Continuation = "";
        public string Title = "";   // playlists, channels
        public string Avatar = "", Subscribers = "", Banner = "";   // channels
        public List<Shelf> Shelves = new List<Shelf>();   // home: rows by topic (Items then empty)
        public string Error;
    }

    // A titled row of the home; Continuation gives more items of that row (YouTube.Browse("", token)).
    public class Shelf
    {
        public string Title = "";
        public List<VideoItem> Items = new List<VideoItem>();
        public string Continuation = "";
    }

    // Async wrappers over the native core's YouTube data calls (network runs on the thread pool,
    // continuations come back on the UI thread through the Tizen synchronization context).
    public static class YouTube
    {
        public sealed class AsyncScope : IDisposable
        {
            private readonly CancellationTokenSource cts = new CancellationTokenSource();
            private readonly CancellationToken token;
            private IntPtr nativeToken = NativeCore.CancelCreate();
            private int refs = 1;
            private int cancelled;
            private int disposed;

            public AsyncScope()
            {
                token = cts.Token;
            }

            public bool IsCancelled => Volatile.Read(ref cancelled) != 0;
            public CancellationToken Token => token;

            public void Cancel()
            {
                Volatile.Write(ref cancelled, 1);
                try { cts.Cancel(); } catch { }
                if (TryAcquire(out IntPtr tok))
                {
                    try
                    {
                        NativeCore.CancelTrigger(tok);
                    }
                    finally
                    {
                        Release();
                    }
                }
            }

            private bool TryAcquire(out IntPtr tok)
            {
                while (true)
                {
                    int cur = Volatile.Read(ref refs);
                    if (cur <= 0)
                    {
                        tok = IntPtr.Zero;
                        return false;
                    }
                    if (Interlocked.CompareExchange(ref refs, cur + 1, cur) == cur)
                    {
                        tok = Volatile.Read(ref nativeToken);
                        if (tok != IntPtr.Zero)
                        {
                            return true;
                        }
                        Release();
                        return false;
                    }
                }
            }

            private void Release()
            {
                if (Interlocked.Decrement(ref refs) == 0)
                {
                    IntPtr tok = Interlocked.Exchange(ref nativeToken, IntPtr.Zero);
                    if (tok != IntPtr.Zero) NativeCore.CancelDestroy(tok);
                    try { cts.Dispose(); } catch { }
                }
            }

            public T Run<T>(Func<T> fn, T onCancelled = default)
            {
                if (IsCancelled) return onCancelled;
                if (!TryAcquire(out IntPtr tok))
                {
                    if (IsCancelled || Volatile.Read(ref disposed) != 0) return onCancelled;
                    T fallbackRes = fn();
                    return IsCancelled ? onCancelled : fallbackRes;
                }
                NativeCore.CancelEnter(tok);
                try
                {
                    if (IsCancelled) return onCancelled;
                    T result = fn();
                    return IsCancelled ? onCancelled : result;
                }
                finally
                {
                    NativeCore.CancelLeave();
                    Release();
                }
            }

            public void Dispose()
            {
                if (Interlocked.Exchange(ref disposed, 1) == 0)
                {
                    Cancel();
                    Release();
                }
            }
        }

        private static Task<T> RunScoped<T>(AsyncScope scope, Func<T> fn, Func<T> onCancelled = null)
        {
            T Fallback() => onCancelled != null ? onCancelled() : default;
            if (scope == null) return Task.Run(fn);
            if (scope.IsCancelled) return Task.FromResult(Fallback());
            return Task.Run(() => scope.IsCancelled ? Fallback() : scope.Run(fn, Fallback()));
        }

        public static Task<FeedPage> Search(string query, string continuation = "", AsyncScope scope = null) =>
            RunScoped(scope, () => ParsePageBin(NativeCore.YtSearch(query, continuation ?? "", out uint len), len),
                      () => new FeedPage { Error = "cancelled" });

        // The videos after videoId in a playlist / mix (page.Title: the list's name).
        public static Task<FeedPage> Playlist(string videoId, string playlistId, AsyncScope scope = null) =>
            RunScoped(scope, () => ParsePageBin(NativeCore.YtPlaylist(videoId, playlistId, out uint len), len),
                      () => new FeedPage { Error = "cancelled" });

        // A whole playlist, in order and paged (page.Title on the first page).
        public static Task<FeedPage> PlaylistPage(string playlistId, string continuation = "", AsyncScope scope = null) =>
            RunScoped(scope, () => ParsePageBin(NativeCore.YtPlaylistPage(playlistId, continuation ?? "", out uint len), len),
                      () => new FeedPage { Error = "cancelled" });

        public static Task<FeedPage> Channel(string channelId, string continuation = "", AsyncScope scope = null) =>
            RunScoped(scope, () => ParsePageBin(NativeCore.YtChannel(channelId, continuation ?? "", out uint len), len),
                      () => new FeedPage { Error = "cancelled" });

        public static Task<ChannelAbout> ChannelAbout(string channelId, AsyncScope scope = null)
        {
            return RunScoped(scope, () => ParseNative(
                NativeCore.YtChannelAbout(channelId),
                root => new ChannelAbout
                {
                    Name = Json.Str(root, "name"),
                    Description = Json.Str(root, "description"),
                    JoinedDate = Json.Str(root, "joinedDate"),
                    ViewCount = Json.Str(root, "viewCount"),
                    Subscribers = Json.Str(root, "subscribers"),
                    Error = Json.Str(root, "error", null),
                },
                err => new ChannelAbout { Error = err }),
                () => new ChannelAbout { Error = "cancelled" });
        }

        public static Task<VideoDetails> Details(string videoId, AsyncScope scope = null)
        {
            return RunScoped(scope, () => ParseNative(
                NativeCore.YtDetails(videoId),
                root =>
                {
                    var d = new VideoDetails
                    {
                        ChannelId = Json.Str(root, "channelId"), Channel = Json.Str(root, "channel"),
                        ChannelAvatar = Json.Str(root, "channelAvatar"), Subscribers = Json.Str(root, "subscribers"),
                        Date = Json.Str(root, "date"), LikeCount = Json.Str(root, "likeCount"),
                        Subscribed = (int)Json.Long(root, "subscribed", -1), Error = Json.Str(root, "error", null),
                    };
                    if (Json.TryArr(root, "chapters", out JsonElement chArr))
                    {
                        foreach (JsonElement o in chArr.EnumerateArray())
                        {
                            long startMs = Json.Long(o, "startMs", -1);
                            string title = Json.Str(o, "title").Trim();
                            if (startMs >= 0 && title.Length > 0)
                            {
                                d.Chapters.Add(new VideoChapter { StartMs = startMs, Title = title });
                            }
                        }
                        d.Chapters.Sort((a, b) => a.StartMs.CompareTo(b.StartMs));
                    }
                    if (Json.TryArr(root, "channels", out JsonElement channelsArr))
                    {
                        foreach (JsonElement o in channelsArr.EnumerateArray())
                        {
                            string id = Json.Str(o, "id").Trim();
                            string name = Json.Str(o, "name").Trim();
                            string avatar = Json.Str(o, "avatar").Trim();
                            string subscribers = Json.Str(o, "subscribers").Trim();
                            if (id.Length > 0 || name.Length > 0)
                            {
                                d.Channels.Add(new ChannelBadge { Id = id, Name = name, Avatar = avatar, Subscribers = subscribers });
                            }
                        }
                    }
                    return d;
                },
                err => new VideoDetails { Error = err }),
                () => new VideoDetails { Error = "cancelled" });
        }

        // Fallback parser for creator-written timestamp lines in video descriptions (e.g. "0:00 Intro", "Intro - 1:23:45").
        public static List<VideoChapter> ParseDescriptionChapters(string description, long durationMs = 0)
        {
            var result = new List<VideoChapter>();
            if (string.IsNullOrWhiteSpace(description))
            {
                return result;
            }
            foreach (string rawLine in description.Split('\n'))
            {
                string line = rawLine.Trim();
                if (line.Length < 4 || line.Length > 300)
                {
                    continue;
                }
                if (TryExtractChapterLine(line, out long startMs, out string title))
                {
                    if (durationMs > 0 && startMs >= durationMs)
                    {
                        continue;
                    }
                    if (title.StartsWith("http://", StringComparison.OrdinalIgnoreCase) ||
                        title.StartsWith("https://", StringComparison.OrdinalIgnoreCase))
                    {
                        continue;
                    }
                    result.Add(new VideoChapter { StartMs = startMs, Title = title });
                }
            }
            result.Sort((a, b) => a.StartMs.CompareTo(b.StartMs));
            int write = 0;
            for (int i = 0; i < result.Count; i++)
            {
                if (write == 0 || result[i].StartMs != result[write - 1].StartMs)
                {
                    result[write++] = result[i];
                }
            }
            if (write < result.Count)
            {
                result.RemoveRange(write, result.Count - write);
            }
            if (result.Count < 2)
            {
                result.Clear();
            }
            return result;
        }

        private static bool TryExtractChapterLine(string line, out long startMs, out string title)
        {
            startMs = 0;
            title = "";
            string s = StripLeadingListPrefix(line);
            if (TryParseLeadingTimestamp(s, out startMs, out int afterTs))
            {
                title = CleanChapterTitle(s.Substring(afterTs));
                return title.Length > 0;
            }
            if (TryParseTrailingTimestamp(s, out startMs, out int beforeTs))
            {
                title = CleanChapterTitle(s.Substring(0, beforeTs));
                return title.Length > 0;
            }
            return false;
        }

        private static string StripLeadingListPrefix(string line)
        {
            int i = 0;
            while (i < line.Length && char.IsWhiteSpace(line[i])) i++;
            if (i < line.Length && (line[i] == '-' || line[i] == '*' || line[i] == '•' ||
                                    line[i] == '–' || line[i] == '—' || line[i] == '▸' || line[i] == '►'))
            {
                int j = i + 1;
                while (j < line.Length && char.IsWhiteSpace(line[j])) j++;
                return line.Substring(j);
            }
            int d = i;
            while (d < line.Length && char.IsDigit(line[d]) && d - i < 3) d++;
            if (d > i && d < line.Length && (line[d] == '.' || line[d] == ')'))
            {
                int j = d + 1;
                while (j < line.Length && char.IsWhiteSpace(line[j])) j++;
                if (TryParseLeadingTimestamp(line.Substring(j), out _, out _))
                {
                    return line.Substring(j);
                }
            }
            return line.Substring(i);
        }

        private static bool TryParseLeadingTimestamp(string s, out long ms, out int nextIndex)
        {
            ms = 0;
            nextIndex = 0;
            if (s.Length < 4) return false;
            int start = 0;
            char close = '\0';
            if (s[0] == '[') { start = 1; close = ']'; }
            else if (s[0] == '(') { start = 1; close = ')'; }

            int end = start;
            while (end < s.Length && (char.IsDigit(s[end]) || (s[end] == ':' && end + 1 < s.Length && char.IsDigit(s[end + 1]))))
            {
                end++;
            }
            if (end == start) return false;
            if (!TryParseTimestampToken(s.AsSpan(start, end - start), out ms)) return false;

            if (close != '\0')
            {
                if (end >= s.Length || s[end] != close) return false;
                end++;
            }
            if (end < s.Length && char.IsLetterOrDigit(s[end])) return false;
            nextIndex = end;
            return true;
        }

        private static bool TryParseTrailingTimestamp(string s, out long ms, out int startIndex)
        {
            ms = 0;
            startIndex = 0;
            int end = s.Length;
            while (end > 0 && char.IsWhiteSpace(s[end - 1])) end--;
            if (end < 4) return false;

            char open = '\0';
            int tokEnd = end;
            if (s[end - 1] == ']') { open = '['; tokEnd--; }
            else if (s[end - 1] == ')') { open = '('; tokEnd--; }

            int tokStart = tokEnd;
            while (tokStart > 0 && (char.IsDigit(s[tokStart - 1]) || s[tokStart - 1] == ':')) tokStart--;
            if (tokStart == tokEnd) return false;
            if (!TryParseTimestampToken(s.AsSpan(tokStart, tokEnd - tokStart), out ms)) return false;

            if (open != '\0')
            {
                if (tokStart == 0 || s[tokStart - 1] != open) return false;
                tokStart--;
            }
            if (tokStart > 0 && char.IsLetterOrDigit(s[tokStart - 1])) return false;
            startIndex = tokStart;
            return true;
        }

        private static bool TryParseTimestampToken(ReadOnlySpan<char> tok, out long ms)
        {
            ms = 0;
            int p0 = 0, p1 = 0, p2 = 0, count = 0;
            int i = 0;
            while (i <= tok.Length)
            {
                if (count >= 3) return false;
                int colon = tok.Slice(i).IndexOf(':');
                ReadOnlySpan<char> seg = colon < 0 ? tok.Slice(i) : tok.Slice(i, colon);
                if (seg.Length == 0 || seg.Length > 3) return false;
                if (count > 0 && seg.Length != 2) return false;
                int v = 0;
                for (int k = 0; k < seg.Length; k++)
                {
                    if (!char.IsDigit(seg[k])) return false;
                    v = v * 10 + (seg[k] - '0');
                }
                if (count == 0) p0 = v;
                else if (count == 1) p1 = v;
                else p2 = v;
                count++;
                if (colon < 0) break;
                i += colon + 1;
            }
            if (count == 2)
            {
                if (p0 < 0 || p0 > 240 || p1 < 0 || p1 >= 60) return false;
                ms = (p0 * 60L + p1) * 1000L;
                return true;
            }
            if (count == 3)
            {
                if (p0 < 0 || p0 > 99 || p1 < 0 || p1 >= 60 || p2 < 0 || p2 >= 60) return false;
                ms = (p0 * 3600L + p1 * 60L + p2) * 1000L;
                return true;
            }
            return false;
        }

        private static string CleanChapterTitle(string raw)
        {
            if (string.IsNullOrEmpty(raw)) return "";
            int a = 0, b = raw.Length - 1;
            while (a <= b && IsTitleSeparator(raw[a])) a++;
            while (b >= a && IsTitleSeparator(raw[b])) b--;
            return a <= b ? raw.Substring(a, b - a + 1).Trim() : "";
        }

        private static bool IsTitleSeparator(char c) =>
            char.IsWhiteSpace(c) || c == '-' || c == '–' || c == '—' || c == ':' || c == '|' || c == '•';

        public static Task<string> Subscribe(string channelId, bool subscribe, AsyncScope scope = null) =>
            RunScoped(scope, () => ParseNative(NativeCore.YtSubscribe(channelId, subscribe), root => Json.Str(root, "error", null), err => err),
                      () => "cancelled");

        // continuation: "" = first page, else a page / sort continuation.
        public static Task<CommentPage> Comments(string videoId, string continuation = "", AsyncScope scope = null) =>
            RunScoped(scope, () => ParseCommentsBin(NativeCore.YtComments(videoId, continuation ?? "", out uint len), len),
                      () => new CommentPage { Error = "cancelled" });

        // Returns (the created comment or null, error or null).
        public static Task<(Comment, string)> PostComment(string createParams, string text, AsyncScope scope = null)
        {
            return RunScoped(scope, () => ParseNative(
                NativeCore.YtPostComment(createParams, text),
                root =>
                {
                    string error = Json.Str(root, "error", null);
                    return (error == null && Json.TryObj(root, "comment", out JsonElement c) ? ToComment(c) : null, error);
                },
                err => ((Comment)null, err)),
                () => ((Comment)null, "cancelled"));
        }

        // A reply in the thread of commentId. Returns (the created reply or null, error or null).
        public static Task<(Comment, string)> PostReply(string videoId, string commentId, string text, AsyncScope scope = null)
        {
            return RunScoped(scope, () => ParseNative(
                NativeCore.YtPostReply(videoId, commentId, text),
                root =>
                {
                    string error = Json.Str(root, "error", null);
                    return (error == null && Json.TryObj(root, "comment", out JsonElement c) ? ToComment(c) : null, error);
                },
                err => ((Comment)null, err)),
                () => ((Comment)null, "cancelled"));
        }

        // action: like, unlike, dislike, undislike. Returns the error or null.
        public static Task<string> CommentAction(string videoId, string commentId, string action, AsyncScope scope = null) =>
            RunScoped(scope, () => ParseNative(NativeCore.YtCommentAction(videoId, commentId, action), root => Json.Str(root, "error", null), err => err),
                      () => "cancelled");

        private static Comment ToComment(JsonElement o)
        {
            return new Comment
            {
                Id = Json.Str(o, "id"), Author = Json.Str(o, "author"), Avatar = Json.Str(o, "avatar"),
                Text = Json.Str(o, "text"), Published = Json.Str(o, "published"), Likes = Json.Str(o, "likes"),
                Replies = Json.Str(o, "replies"), Pinned = Json.Bool(o, "pinned"), Creator = Json.Bool(o, "creator"),
                ReplyToken = Json.Str(o, "replyToken"),
                Liked = Json.Bool(o, "liked"), Disliked = Json.Bool(o, "disliked"),
            };
        }

        public static Task<FeedPage> Related(string videoId, string continuation = "", AsyncScope scope = null) =>
            RunScoped(scope, () => ParsePageBin(NativeCore.YtRelated(videoId, continuation ?? "", out uint len), len),
                      () => new FeedPage { Error = "cancelled" });

        // Signed-in feeds: FEwhat_to_watch (recommended), FEsubscriptions, FEhistory.
        public static Task<FeedPage> Browse(string browseId, string continuation = "", AsyncScope scope = null) =>
            RunScoped(scope, () => ParsePageBin(NativeCore.YtBrowse(browseId, continuation ?? "", out uint len), len),
                      () => new FeedPage { Error = "cancelled" });

        public static Task<List<string>> Suggest(string query, AsyncScope scope = null)
        {
            return RunScoped(scope, () => ParseNative(
                NativeCore.YtSuggest(query),
                root =>
                {
                    var list = new List<string>();
                    if (Json.TryArr(root, "suggestions", out JsonElement arr))
                    {
                        list.Capacity = arr.GetArrayLength();
                        foreach (JsonElement o in arr.EnumerateArray())
                        {
                            if (o.ValueKind == JsonValueKind.String)
                            {
                                string s = o.GetString();
                                if (s != null) list.Add(s);
                            }
                        }
                    }
                    return list;
                },
                _ => new List<string>()),
                () => new List<string>());
        }

        public static Task<List<SkipSegment>> SponsorSegments(string videoId, AsyncScope scope = null)
        {
            return RunScoped(scope, () => ParseNative(
                NativeCore.SbSegments(videoId),
                root =>
                {
                    var list = new List<SkipSegment>();
                    if (Json.TryArr(root, "segments", out JsonElement arr))
                    {
                        foreach (JsonElement o in arr.EnumerateArray())
                        {
                            list.Add(new SkipSegment
                            {
                                Category = Json.Str(o, "category"),
                                StartMs = (long)(Json.Num(o, "start") * 1000),
                                EndMs = (long)(Json.Num(o, "end") * 1000),
                            });
                        }
                    }
                    list.Sort((a, b) => a.StartMs.CompareTo(b.StartMs));
                    return list;
                },
                _ => new List<SkipSegment>()),
                () => new List<SkipSegment>());
        }

        public static bool SignedIn() =>
            ParseNative(NativeCore.AuthStatus(), root => Json.Bool(root, "signedIn"), _ => false);

        // {deviceCode, userCode, verificationUrl, qrUrl, interval, expiresIn} or {error}
        public static Task<object> BeginSignIn(AsyncScope scope = null) =>
            RunScoped(scope, () => Call(NativeCore.AuthBegin()), () => (object)new Dictionary<string, object> { ["error"] = "cancelled" });

        // "pending" | "slow_down" | "done" | "denied" | "expired" | "failed"
        public static Task<string> PollSignIn(string deviceCode, AsyncScope scope = null) =>
            RunScoped(scope, () => ParseNative(NativeCore.AuthPoll(deviceCode), root => Json.Str(root, "status", "failed"), _ => "failed"),
                      () => "cancelled");

        public static void SignOut() => NativeCore.AuthSignOut();

        // Why the last PlayerCreateYouTube failed. No network call.
        public static PlayError LastPlayError()
        {
            return ParseNative(
                NativeCore.PlayerLastError(),
                root => new PlayError
                {
                    Kind = Json.Str(root, "kind", "other"), Status = Json.Str(root, "status"), Reason = Json.Str(root, "reason"),
                    Detail = Json.Str(root, "detail"), SignedIn = Json.Bool(root, "signedIn"),
                },
                err => new PlayError { Detail = err });
        }

        // What the player resolved (qualities, audio tracks, captions...). No network call.
        public static PlaybackInfo Playback(IntPtr player)
        {
            return ParseNative(
                NativeCore.PlayerFormats(player),
                root =>
                {
                    var info = new PlaybackInfo
                    {
                        Live = Json.Bool(root, "live", false),
                        Client = Json.Str(root, "client"),
                        Container = Json.Str(root, "container"),
                        ColorPrimaries = (int)Json.Long(root, "colorPrimaries"),
                        ColorTransfer = (int)Json.Long(root, "colorTransfer"),
                        ColorBits = (int)Json.Long(root, "colorBits"),
                        ColorRange = (int)Json.Long(root, "colorRange"),
                        ContainerHdr = Json.Bool(root, "containerHdr", false),
                        Title = Json.Str(root, "title"),
                        Description = Json.Str(root, "description"),
                        Views = Json.Str(root, "views"),
                        ChannelId = Json.Str(root, "channelId"),
                        StoryboardSpec = Json.Str(root, "storyboardSpec"),
                        AudioTrack = Json.Str(root, "audioTrack"),
                        AudioCodec = Json.Str(root, "audioCodec"),
                        AudioBitrate = Json.Long(root, "audioBitrate"),
                    };
                    if (Json.TryObj(root, "current", out JsonElement cur))
                    {
                        info.Current = ToQuality(cur);
                    }
                    if (Json.TryArr(root, "available", out JsonElement avail))
                    {
                        foreach (JsonElement o in avail.EnumerateArray())
                        {
                            info.Qualities.Add(ToQuality(o));
                        }
                    }
                    if (Json.TryArr(root, "audioTracks", out JsonElement tracks))
                    {
                        foreach (JsonElement o in tracks.EnumerateArray())
                        {
                            bool orig = Json.Bool(o, "original", Json.Bool(o, "default"));
                            info.AudioTracks.Add(new AudioTrack
                            {
                                Id = Json.Str(o, "id"),
                                Name = Json.Str(o, "name"),
                                Default = orig,
                                Original = orig,
                                AutoDubbed = Json.Bool(o, "autoDubbed"),
                                Descriptive = Json.Bool(o, "descriptive"),
                            });
                        }
                    }
                    if (Json.TryArr(root, "captions", out JsonElement caps))
                    {
                        foreach (JsonElement o in caps.EnumerateArray())
                        {
                            info.Captions.Add(new CaptionTrack
                            {
                                Url = Json.Str(o, "url"), Lang = Json.Str(o, "lang"), Name = Json.Str(o, "name"),
                                Auto = Json.Bool(o, "auto"), Translatable = Json.Bool(o, "translatable"),
                            });
                        }
                    }
                    if (Json.TryArr(root, "translations", out JsonElement trans))
                    {
                        foreach (JsonElement o in trans.EnumerateArray())
                        {
                            info.Translations[Json.Str(o, "code")] = Json.Str(o, "name");
                        }
                    }
                    return info;
                },
                _ => new PlaybackInfo());
        }

        // Timed subtitle lines of a caption track, machine-translated when translateTo is set. Null on error.
        public static Task<List<CaptionCue>> Captions(string url, string translateTo = "", AsyncScope scope = null) =>
            RunScoped(scope, () => ParseCaptionsBin(NativeCore.YtCaptions(url, translateTo ?? "", out uint len), len));

        public static Task<AccountInfo> Account(AsyncScope scope = null)
        {
            return RunScoped(scope, () => ParseNative(
                NativeCore.AuthAccount(),
                root => new AccountInfo
                {
                    Name = Json.Str(root, "name"), Handle = Json.Str(root, "handle"), Photo = Json.Str(root, "photo"),
                    Error = Json.Str(root, "error", null),
                },
                err => new AccountInfo { Error = err }),
                () => new AccountInfo { Error = "cancelled" });
        }

        // All signed-in accounts (cached profiles; no network call). The active one has Active == true.
        public static List<ProfileAccount> Accounts()
        {
            return ParseNative(
                NativeCore.AuthAccounts(),
                root =>
                {
                    var list = new List<ProfileAccount>();
                    if (Json.TryArr(root, "accounts", out JsonElement arr))
                    {
                        list.Capacity = arr.GetArrayLength();
                        foreach (JsonElement o in arr.EnumerateArray())
                        {
                            list.Add(new ProfileAccount
                            {
                                Id = Json.Str(o, "id"), Name = Json.Str(o, "name"), Handle = Json.Str(o, "handle"),
                                Photo = Json.Str(o, "photo"), Active = Json.Bool(o, "active"),
                            });
                        }
                    }
                    return list;
                },
                _ => new List<ProfileAccount>());
        }

        // Makes the account with this id active. True on success.
        public static bool SwitchAccount(string id) =>
            ParseNative(NativeCore.AuthSwitch(id), root => Json.Str(root, "error", null) == null, _ => false);

        public static string ActiveAccountId() => Accounts().Find(a => a.Active)?.Id ?? "";

        private static VideoQuality ToQuality(JsonElement o)
        {
            return new VideoQuality
            {
                Width = (int)Json.Long(o, "width"),
                Height = (int)Json.Long(o, "height"),
                Fps = (int)Json.Long(o, "fps"),
                FpsNum = (int)Json.Long(o, "fpsNum"),
                FpsDen = (int)Json.Long(o, "fpsDen"),
                Codec = Json.Str(o, "codec"),
                Bitrate = Json.Long(o, "bitrate"),
                Hdr = Json.Bool(o, "hdr"),
                HdrMode = Json.Str(o, "hdr_mode")
            };
        }

        // Zero-copy little-endian binary reader matching BinWriter in core/src/core.cpp.
        private ref struct BinReader
        {
            private readonly ReadOnlySpan<byte> buf;
            private int pos;

            public BinReader(ReadOnlySpan<byte> data)
            {
                buf = data;
                pos = 0;
            }

            public byte U8()
            {
                if (pos >= buf.Length) throw new InvalidOperationException("truncated binary payload");
                return buf[pos++];
            }

            public uint U32()
            {
                if (buf.Length - pos < 4) throw new InvalidOperationException("truncated binary payload");
                uint v = BinaryPrimitives.ReadUInt32LittleEndian(buf.Slice(pos, 4));
                pos += 4;
                return v;
            }

            public int I32()
            {
                if (buf.Length - pos < 4) throw new InvalidOperationException("truncated binary payload");
                int v = BinaryPrimitives.ReadInt32LittleEndian(buf.Slice(pos, 4));
                pos += 4;
                return v;
            }

            public long I64()
            {
                if (buf.Length - pos < 8) throw new InvalidOperationException("truncated binary payload");
                long v = BinaryPrimitives.ReadInt64LittleEndian(buf.Slice(pos, 8));
                pos += 8;
                return v;
            }

            public string Str()
            {
                int len = checked((int)U32());
                if (len == 0) return "";
                if (len < 0 || buf.Length - pos < len) throw new InvalidOperationException("truncated binary string");
                string s = Encoding.UTF8.GetString(buf.Slice(pos, len));
                pos += len;
                return s;
            }

            public string KindStr()
            {
                int len = checked((int)U32());
                if (len == 0) return "video";
                if (len < 0 || buf.Length - pos < len) throw new InvalidOperationException("truncated binary string");
                ReadOnlySpan<byte> slice = buf.Slice(pos, len);
                pos += len;
                if (slice.SequenceEqual("video"u8)) return "video";
                if (slice.SequenceEqual("playlist"u8)) return "playlist";
                if (slice.SequenceEqual("mix"u8)) return "mix";
                return Encoding.UTF8.GetString(slice);
            }
        }

        private static List<VideoItem> ReadFeedItems(ref BinReader r)
        {
            int count = checked((int)r.U32());
            var items = new List<VideoItem>(count);
            for (int i = 0; i < count; i++)
            {
                items.Add(new VideoItem
                {
                    Id = r.Str(),
                    Title = r.Str(),
                    Channel = r.Str(),
                    ChannelAvatar = r.Str(),
                    Duration = r.Str(),
                    Views = r.Str(),
                    Published = r.Str(),
                    Thumbnail = r.Str(),
                    PlaylistId = r.Str(),
                    Kind = r.KindStr(),
                    Live = r.U8() != 0,
                    WatchedPercent = r.I32(),
                });
            }
            return items;
        }

        private static unsafe FeedPage ParsePageBin(IntPtr ptr, uint len)
        {
            if (ptr == IntPtr.Zero)
            {
                return new FeedPage { Error = "null response" };
            }
            try
            {
                if (len == 0)
                {
                    return new FeedPage { Error = "empty response" };
                }
                var r = new BinReader(new ReadOnlySpan<byte>((void*)ptr, checked((int)len)));
                if (r.U8() == 0)
                {
                    return new FeedPage { Error = r.Str() };
                }
                var page = new FeedPage
                {
                    Continuation = r.Str(),
                    Title = r.Str(),
                    Avatar = r.Str(),
                    Subscribers = r.Str(),
                    Banner = r.Str(),
                    Items = ReadFeedItems(ref r),
                    Highlights = ReadFeedItems(ref r),
                };
                int shelfCount = checked((int)r.U32());
                if (shelfCount > 0)
                {
                    page.Shelves.Capacity = shelfCount;
                    for (int i = 0; i < shelfCount; i++)
                    {
                        page.Shelves.Add(new Shelf
                        {
                            Title = r.Str(),
                            Continuation = r.Str(),
                            Items = ReadFeedItems(ref r),
                        });
                    }
                }
                return page;
            }
            catch (Exception e)
            {
                return new FeedPage { Error = e.Message };
            }
            finally
            {
                NativeCore.Free(ptr);
            }
        }

        private static unsafe CommentPage ParseCommentsBin(IntPtr ptr, uint len)
        {
            if (ptr == IntPtr.Zero)
            {
                return new CommentPage { Error = "null response" };
            }
            try
            {
                if (len == 0)
                {
                    return new CommentPage { Error = "empty response" };
                }
                var r = new BinReader(new ReadOnlySpan<byte>((void*)ptr, checked((int)len)));
                if (r.U8() == 0)
                {
                    return new CommentPage { Error = r.Str() };
                }
                var page = new CommentPage
                {
                    Continuation = r.Str(),
                    Count = r.Str(),
                    SortTop = r.Str(),
                    SortNewest = r.Str(),
                    CreateParams = r.Str(),
                    Disabled = r.U8() != 0,
                };
                int count = checked((int)r.U32());
                if (count > 0)
                {
                    page.Items.Capacity = count;
                    for (int i = 0; i < count; i++)
                    {
                        var c = new Comment
                        {
                            Id = r.Str(),
                            Author = r.Str(),
                            Avatar = r.Str(),
                            Text = r.Str(),
                            Published = r.Str(),
                            Likes = r.Str(),
                            Replies = r.Str(),
                            ReplyToken = r.Str(),
                        };
                        byte flags = r.U8();
                        c.Pinned = (flags & 1) != 0;
                        c.Creator = (flags & 2) != 0;
                        c.Liked = (flags & 4) != 0;
                        c.Disliked = (flags & 8) != 0;
                        page.Items.Add(c);
                    }
                }
                return page;
            }
            catch (Exception e)
            {
                return new CommentPage { Error = e.Message };
            }
            finally
            {
                NativeCore.Free(ptr);
            }
        }

        private static unsafe List<CaptionCue> ParseCaptionsBin(IntPtr ptr, uint len)
        {
            if (ptr == IntPtr.Zero)
            {
                return null;
            }
            try
            {
                if (len == 0)
                {
                    return null;
                }
                var r = new BinReader(new ReadOnlySpan<byte>((void*)ptr, checked((int)len)));
                if (r.U8() == 0)
                {
                    return null;
                }
                int count = checked((int)r.U32());
                var list = new List<CaptionCue>(count);
                for (int i = 0; i < count; i++)
                {
                    list.Add(new CaptionCue
                    {
                        StartMs = r.I64(),
                        EndMs = r.I64(),
                        Text = r.Str(),
                    });
                }
                list.Sort((a, b) => a.StartMs.CompareTo(b.StartMs));
                return list;
            }
            catch
            {
                return null;
            }
            finally
            {
                NativeCore.Free(ptr);
            }
        }

        private static unsafe T ParseNative<T>(IntPtr json, Func<JsonElement, T> read, Func<string, T> onError)
        {
            if (json == IntPtr.Zero)
            {
                return onError("null response");
            }
            try
            {
                ReadOnlySpan<byte> utf8 = MemoryMarshal.CreateReadOnlySpanFromNullTerminated((byte*)json);
                var reader = new Utf8JsonReader(utf8);
                using JsonDocument doc = JsonDocument.ParseValue(ref reader);
                return read(doc.RootElement);
            }
            catch (Exception e)
            {
                return onError(e.Message);
            }
            finally
            {
                NativeCore.Free(json);
            }
        }

        public static unsafe object Call(IntPtr json)
        {
            if (json == IntPtr.Zero)
            {
                return new Dictionary<string, object> { ["error"] = "null response" };
            }
            try
            {
                ReadOnlySpan<byte> utf8 = MemoryMarshal.CreateReadOnlySpanFromNullTerminated((byte*)json);
                return Json.Parse(utf8);
            }
            catch (Exception e)
            {
                return new Dictionary<string, object> { ["error"] = e.Message };
            }
            finally
            {
                NativeCore.Free(json);
            }
        }
    }
}
