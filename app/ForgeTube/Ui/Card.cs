using System;
using System.Collections.Generic;
using ForgeTube.Data;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;
using static ForgeTube.I18n;

namespace ForgeTube.Ui
{
    // A video card: rounded 16:9 thumbnail with an info box under it that lights up when focused,
    // duration badge bottom right, and a red progress bar for started videos.
    // Built in two steps for smooth scrolling: the constructor only makes the cheap frame (thumbnail, info box);
    // Fill() adds the texts and starts the thumbnail, when the card is about to be seen (UiWork).
    public class Card : View
    {
        public VideoItem Item { get; private set; }
        public bool Filled { get; private set; }
        public bool Shown { get; private set; } = true;   // managed mirror of Visibility (rows show / hide far cards)

        private readonly int width, thumbH;
        private static readonly Color FocusBackColor = new Color(0f, 0f, 0f, 0.55f);
        private static readonly Color BadgeBg = new Color(0f, 0f, 0f, 0.82f);
        private readonly View focusBack;
        private readonly ImageView thumb;
        private readonly View info;
        private readonly View progress;
        private TextLabel duration, title, meta, channel;
        private ImageView channelIcon;
        private Animation zoom, shiftAnim;
        private int neighborShift;
        private bool focused;
        private bool titleMarqueeActive;
        private bool thumbLoaded;
        private string loadedThumbUrl;
        private string loadedChannelAvatarUrl;
        private int thumbGen;
        private int avatarGen;
        private bool cardDisposed;

        private const int PreloadDwellMs = 1100;
        private const int MarqueeDwellMs = 450;
        private const long PreloadNavWindowMs = 10000;
        private const long PreloadClientTtlMs = 45000;
        private const int MaxRecentPreloads = 8;
        private static Tizen.NUI.Timer preloadTimer;
        private static Card pendingPreloadCard;
        private static Tizen.NUI.Timer marqueeTimer;
        private static Card pendingMarqueeCard;
        private static readonly Dictionary<string, long> recentPreloads = new Dictionary<string, long>(12);
        private static long lastNavAtMs;
        private static int preloadInFlight;

        public static void NoteNavigation()
        {
            lastNavAtMs = Environment.TickCount64;
        }

        private static bool IsRecentlyPreloaded(string id, long nowMs)
        {
            return recentPreloads.TryGetValue(id, out long ts) && nowMs - ts < PreloadClientTtlMs;
        }

        private static void RememberPreload(string id, long nowMs)
        {
            List<string> expired = null;
            string oldestKey = null;
            long oldestTs = long.MaxValue;
            foreach (KeyValuePair<string, long> kv in recentPreloads)
            {
                if (nowMs - kv.Value >= PreloadClientTtlMs)
                {
                    if (expired == null) expired = new List<string>(4);
                    expired.Add(kv.Key);
                }
                else if (kv.Value < oldestTs)
                {
                    oldestTs = kv.Value;
                    oldestKey = kv.Key;
                }
            }
            if (expired != null)
            {
                foreach (string k in expired) recentPreloads.Remove(k);
            }
            if (recentPreloads.Count >= MaxRecentPreloads && !recentPreloads.ContainsKey(id) && oldestKey != null)
            {
                recentPreloads.Remove(oldestKey);
            }
            recentPreloads[id] = nowMs;
        }

        public static void CancelPendingPreload()
        {
            pendingPreloadCard = null;
            preloadTimer?.Stop();
        }

        private static void CancelPendingMarquee()
        {
            pendingMarqueeCard = null;
            marqueeTimer?.Stop();
        }

        private static void ScheduleTitleMarquee(Card card)
        {
            pendingMarqueeCard = card;
            if (marqueeTimer == null)
            {
                marqueeTimer = new Tizen.NUI.Timer(MarqueeDwellMs);
                marqueeTimer.Tick += OnMarqueeTimer;
            }
            else
            {
                marqueeTimer.Stop();
            }
            marqueeTimer.Start();
        }

        private static bool OnMarqueeTimer(object sender, Tizen.NUI.Timer.TickEventArgs e)
        {
            Card c = pendingMarqueeCard;
            pendingMarqueeCard = null;
            if (c == null || c.Disposed || !c.focused || !c.Shown || !c.Filled || c.title == null || !c.TitleOverflows())
            {
                return false;
            }
            c.titleMarqueeActive = true;
            c.title.AutoScrollStopMode = AutoScrollStopMode.Immediate;
            c.title.Ellipsis = false;
            c.title.AutoScrollSpeed = 55;
            c.title.AutoScrollLoopCount = 2;
            c.title.AutoScrollGap = 48;
            c.title.AutoScrollLoopDelay = 0.8f;
            c.title.EnableAutoScroll = true;
            return false;
        }

        private static void SchedulePreload(Card card)
        {
            if (card?.Item == null || string.IsNullOrEmpty(card.Item.Id) || card.Item.Kind == "playlist")
            {
                CancelPendingPreload();
                return;
            }
            long nowMs = Environment.TickCount64;
            if (lastNavAtMs <= 0 || nowMs - lastNavAtMs > PreloadNavWindowMs || IsRecentlyPreloaded(card.Item.Id, nowMs))
            {
                CancelPendingPreload();
                return;
            }
            pendingPreloadCard = card;
            if (preloadTimer == null)
            {
                preloadTimer = new Tizen.NUI.Timer(PreloadDwellMs);
                preloadTimer.Tick += OnPreloadTimer;
            }
            else
            {
                preloadTimer.Stop();
            }
            preloadTimer.Start();
        }

        private static bool OnPreloadTimer(object sender, Tizen.NUI.Timer.TickEventArgs e)
        {
            Card c = pendingPreloadCard;
            pendingPreloadCard = null;
            if (c == null || c.Disposed || !c.focused || !c.Shown || c.Item == null || UiWork.Moving)
            {
                return false;
            }
            string id = c.Item.Id;
            if (string.IsNullOrEmpty(id) || c.Item.Kind == "playlist")
            {
                return false;
            }
            long nowMs = Environment.TickCount64;
            if (IsRecentlyPreloaded(id, nowMs))
            {
                return false;
            }
            if (System.Threading.Interlocked.CompareExchange(ref preloadInFlight, 1, 0) != 0)
            {
                return false;
            }
            RememberPreload(id, nowMs);
            System.Threading.Tasks.Task.Run(() =>
            {
                try
                {
                    NativeCore.YtPreload(id);
                }
                catch (Exception)
                {
                }
                finally
                {
                    System.Threading.Interlocked.Exchange(ref preloadInFlight, 0);
                }
            });
            return false;
        }

        public Card(VideoItem item, int width = Theme.CardWidth)
        {
            using var _prof = Util.Prof.Scope("ui.Card.ctor");
            Item = item;
            this.width = width;
            thumbH = Theme.ThumbHeight(width);
            int cardH = Theme.CardHeight(width);
            Size = new Size(width, cardH);
            // Scale around the centre so neighbours are overlapped evenly.
            PivotPoint = Tizen.NUI.PivotPoint.Center;
            PositionUsesPivotPoint = false;  // positions stay top-left based

            // Pre-allocated non-blurred drop backing: avoids creating/destroying a 24px Gaussian BoxShadow
            // shader on every D-pad focus change under Tizen's global 4x MSAA.
            focusBack = Widgets.Rounded(FocusBackColor, width + 4, cardH + 2, Theme.CardRadius + 2);
            focusBack.Position = new Position(-2, 5);
            focusBack.Hide();
            Add(focusBack);

            // Native Tizen 10 GPU-rounded placeholder surface while the thumbnail is deferred or loading.
            thumb = new ImageView { Size = new Size(width, thumbH + Theme.CardRadius), BackgroundColor = Theme.Surface };
            Widgets.Round(thumb, Theme.CardRadius);
            Add(thumb);

            // Single GPU-rounded info panel (bottom corners only): replaces the round9.9 nine-patch
            // texture plus top-seam patch view (saves 1 view node + 1 texture bind per card).
            info = new View
            {
                Position = new Position(0, thumbH),
                Size = new Size(width, Theme.CardInfoHeight),
                BackgroundColor = Theme.CardInfo,
            };
            Widgets.RoundBottom(info, Theme.CardRadius);
            Add(info);

            // On top of the info box's edge: the watched-fraction bar sits on the seam.
            progress = Widgets.Box(Theme.Accent, 0, 5);
            progress.Position = new Position(0, thumbH - 5);
            Add(progress);
            UpdateProgress();
        }

        // Called by Show / Hide of the row: remembers the state without a native read.
        public void SetShown(bool shown)
        {
            if (shown != Shown)
            {
                Shown = shown;
                Widgets.SetVisible(this, shown);
                if (!shown)
                {
                    if (pendingPreloadCard == this)
                    {
                        CancelPendingPreload();
                    }
                    if (pendingMarqueeCard == this)
                    {
                        CancelPendingMarquee();
                    }
                    StopTitleMarquee();
                }
                else if (focused && Filled)
                {
                    SyncTitleMarquee();
                }
            }
        }

        private static (int w, int h) ThumbDecodeSize(string url, int displayW, int displayH)
        {
            // Never upscale 320x180 mqdefault.jpg thumbnails into larger RGBA GPU textures.
            if (url != null && url.IndexOf("mqdefault", StringComparison.Ordinal) >= 0)
            {
                return (Math.Min(displayW, 320), Math.Min(displayH, 180));
            }
            return (displayW, displayH);
        }

        // Texts, duration badge and thumbnail. Text labels are what costs (shaping on the UI thread).
        public void Fill()
        {
            if (Filled)
            {
                return;
            }
            using var _prof = Util.Prof.Scope("ui.Card.Fill");
            Filled = true;
            string badge = Item.Live ? T("LIVE") : Item.Duration;
            if (!string.IsNullOrEmpty(badge))
            {
                if (duration == null)
                {
                    duration = Widgets.Label(" " + badge + " ", Theme.SmallSize - 2, Theme.Text);
                    Widgets.Round(duration, 4);
                    duration.ParentOrigin = Tizen.NUI.ParentOrigin.TopLeft;
                    duration.PivotPoint = Tizen.NUI.PivotPoint.BottomRight;
                    duration.PositionUsesPivotPoint = true;
                    duration.Position = new Position(width - 8, thumbH - 10);
                    thumb.Add(duration);
                }
                else
                {
                    duration.Text = " " + badge + " ";
                    duration.Show();
                }
                duration.BackgroundColor = Item.Live ? Theme.Accent : BadgeBg;
            }
            else if (duration != null)
            {
                duration.Hide();
            }

            if (title == null)
            {
                title = Widgets.Label(Item.Title, Theme.BodySize, Theme.Text, width - 24, 32);
                title.AutoScrollStopMode = AutoScrollStopMode.Immediate;
                title.Position = new Position(12, 8);
                info.Add(title);

                meta = Widgets.Label(StatsLine(Item), Theme.SmallSize - 1, Theme.TextDim, width - 24, 26);
                meta.Position = new Position(12, 43);
                info.Add(meta);

                channel = Widgets.Label(Item.Channel ?? "", Theme.SmallSize, Theme.TextDim, width - 24, 26);
                channel.Position = new Position(12, 72);
                info.Add(channel);
            }
            else
            {
                title.Text = Item.Title;
                title.Show();
                meta.Text = StatsLine(Item);
                meta.Show();
                channel.Text = Item.Channel ?? "";
                channel.Show();
            }
            SyncChannelIcon(Item.ChannelAvatar);
            ApplyFocusColors();

            if (!string.IsNullOrEmpty(Item.Thumbnail))
            {
                LoadThumb(Item.Thumbnail);
            }
        }

        private void LoadThumb(string url)
        {
            thumbLoaded = true;
            loadedThumbUrl = url;
            int g = ++thumbGen;
            (int dw, int dh) = ThumbDecodeSize(url, width, (int)thumb.SizeHeight);
            string cached = NativeCore.ThumbTryCached(url);
            if (cached != null)
            {
                Widgets.RoundedImage(thumb, cached, focused ? Theme.CardRadiusFocused : Theme.CardRadius, dw, dh);
                return;
            }
            UiGuard.Fire("Card.Thumb", async () =>
            {
                string local = await System.Threading.Tasks.Task.Run(() => NativeCore.ThumbFetch(url));
                if (cardDisposed || g != thumbGen || !Filled || loadedThumbUrl != url)
                {
                    return;
                }
                Widgets.RoundedImage(thumb, local ?? url, focused ? Theme.CardRadiusFocused : Theme.CardRadius, dw, dh);
            });
        }

        private void SyncChannelIcon(string url)
        {
            if (!string.IsNullOrEmpty(url))
            {
                if (channelIcon == null)
                {
                    channelIcon = Widgets.Round(new ImageView { Size = new Size(20, 20), Position = new Position(12, 75), BackgroundColor = Theme.SurfaceHigh }, 10);
                    info.Add(channelIcon);
                }
                else
                {
                    channelIcon.Show();
                }
                if (loadedChannelAvatarUrl != url)
                {
                    loadedChannelAvatarUrl = url;
                    int g = ++avatarGen;
                    string cached = NativeCore.ThumbTryCached(url);
                    if (cached != null)
                    {
                        Widgets.RoundedImage(channelIcon, cached, 10, 24, 24);
                    }
                    else
                    {
                        UiGuard.Fire("Card.Avatar", async () =>
                        {
                            string local = await System.Threading.Tasks.Task.Run(() => NativeCore.ThumbFetch(url));
                            if (cardDisposed || g != avatarGen || !Filled || channelIcon == null || loadedChannelAvatarUrl != url)
                            {
                                return;
                            }
                            Widgets.RoundedImage(channelIcon, local ?? url, 10, 24, 24);
                        });
                    }
                }
                channel.PositionX = 38;
                channel.SizeWidth = width - 50;
            }
            else
            {
                if (channelIcon != null)
                {
                    avatarGen++;
                    channelIcon.ResourceUrl = "";
                    channelIcon.Hide();
                }
                loadedChannelAvatarUrl = null;
                channel.PositionX = 12;
                channel.SizeWidth = width - 24;
            }
        }

        // Releases GPU thumbnail texture and (unless keepLabels is true for pooled cards) disposes text views.
        public void Unload(bool force = false, bool keepLabels = false)
        {
            if ((!Filled && (keepLabels || (title == null && duration == null && channelIcon == null))) || (focused && !force))
            {
                return;
            }
            Filled = false;
            thumbGen++;
            avatarGen++;
            if (thumbLoaded)
            {
                thumbLoaded = false;
                loadedThumbUrl = null;
                thumb.ResourceUrl = "";
            }
            loadedChannelAvatarUrl = null;
            if (keepLabels)
            {
                if (pendingMarqueeCard == this)
                {
                    CancelPendingMarquee();
                }
                StopTitleMarquee();
                duration?.Hide();
                title?.Hide();
                meta?.Hide();
                channel?.Hide();
                if (channelIcon != null)
                {
                    channelIcon.ResourceUrl = "";
                    channelIcon.Hide();
                }
                return;
            }
            if (duration != null)
            {
                thumb.Remove(duration);
                duration.Dispose();
                duration = null;
            }
            if (title != null)
            {
                titleMarqueeActive = false;
                info.Remove(title);
                title.Dispose();
                title = null;
            }
            if (meta != null)
            {
                info.Remove(meta);
                meta.Dispose();
                meta = null;
            }
            if (channel != null)
            {
                info.Remove(channel);
                channel.Dispose();
                channel = null;
            }
            if (channelIcon != null)
            {
                info.Remove(channelIcon);
                channelIcon.Dispose();
                channelIcon = null;
            }
        }

        // The same video in a fresher page (or a recycled card bound to another video): keeps or updates texts & thumb.
        public void Rebind(VideoItem item)
        {
            bool changed = Item?.Id != item?.Id || Item?.Thumbnail != item?.Thumbnail;
            Item = item;
            if (Filled)
            {
                StopTitleMarquee();
                title.Text = item.Title;
                SyncTitleMarquee();
                meta.Text = StatsLine(item);
                channel.Text = item.Channel ?? "";
                SyncChannelIcon(item.ChannelAvatar);
                string badge = item.Live ? T("LIVE") : item.Duration;
                if (!string.IsNullOrEmpty(badge))
                {
                    if (duration == null)
                    {
                        duration = Widgets.Label(" " + badge + " ", Theme.SmallSize - 2, Theme.Text);
                        Widgets.Round(duration, 4);
                        duration.ParentOrigin = Tizen.NUI.ParentOrigin.TopLeft;
                        duration.PivotPoint = Tizen.NUI.PivotPoint.BottomRight;
                        duration.PositionUsesPivotPoint = true;
                        duration.Position = new Position(width - 8, thumbH - 10);
                        thumb.Add(duration);
                    }
                    else
                    {
                        duration.Text = " " + badge + " ";
                        duration.Show();
                    }
                    duration.BackgroundColor = item.Live ? Theme.Accent : BadgeBg;
                }
                else if (duration != null)
                {
                    duration.Hide();
                }
                if (changed || (!thumbLoaded && !string.IsNullOrEmpty(item.Thumbnail)))
                {
                    if (string.IsNullOrEmpty(item.Thumbnail))
                    {
                        thumbGen++;
                        thumbLoaded = false;
                        loadedThumbUrl = null;
                        thumb.ResourceUrl = "";
                    }
                    else if (loadedThumbUrl != item.Thumbnail)
                    {
                        thumb.ResourceUrl = "";
                        LoadThumb(item.Thumbnail);
                    }
                }
            }
            UpdateProgress();
        }

        private static string StatsLine(VideoItem item)
        {
            bool hasV = !string.IsNullOrEmpty(item.Views);
            bool hasP = !string.IsNullOrEmpty(item.Published);
            if (hasV && hasP) return string.Concat(item.Views, " • ", item.Published);
            return hasV ? item.Views : (hasP ? item.Published : "");
        }

        public void UpdateProgress()
        {
            // Prefer our local position when played here (reflects rewinds accurately); fall back to YouTube's.
            double p = LocalStore.HasPosition(Item.Id) ? LocalStore.Progress(Item.Id) : Item.WatchedPercent / 100.0;
            progress.SizeWidth = (float)(width * p);
            Widgets.SetVisible(progress, p > 0.01);
        }

        // ------------------------------------------------------------------ focus

        private static readonly Vector3 FocusedScale = new Vector3(Theme.FocusScale, Theme.FocusScale, 1f);

        public void SetFocused(bool focused)
        {
            if (focused == this.focused)
            {
                return;
            }
            using var _prof = Util.Prof.Scope("ui.Card.SetFocused");
            this.focused = focused;
            ApplyFocusColors();
            float r = focused ? Theme.CardRadiusFocused : Theme.CardRadius;
            Widgets.Round(thumb, r);
            Widgets.RoundBottom(info, r);
            Widgets.SetVisible(focusBack, focused);
            Widgets.Round(focusBack, r + 2);
            if (zoom == null)
            {
                zoom = new Animation(170);
            }
            else
            {
                zoom.Stop();
                zoom.Clear();
            }
            zoom.AnimateTo(this, "Scale", focused ? FocusedScale : Vector3.One, Widgets.ExpressiveSpring);
            zoom.Play();
            if (focused)
            {
                RaiseToTop();
                SchedulePreload(this);
            }
            else if (pendingPreloadCard == this)
            {
                CancelPendingPreload();
            }
        }

        // Elastic M3E neighbor push-apart: gently nudges immediate left/right neighbors away from the focused card.
        public void SetNeighborShift(float baseX, int dir, bool animate = true)
        {
            if (dir == neighborShift)
            {
                return;
            }
            neighborShift = dir;
            float targetX = baseX + dir * 10f;
            if (animate)
            {
                shiftAnim = Widgets.SlideX(this, targetX, shiftAnim, 170, Widgets.ExpressiveSoft);
            }
            else
            {
                shiftAnim?.Stop();
                PositionX = targetX;
            }
        }

        public void ResetNeighborShift()
        {
            neighborShift = 0;
            shiftAnim?.Stop();
        }

        protected override void Dispose(DisposeTypes type)
        {
            cardDisposed = true;
            thumbGen++;
            avatarGen++;
            if (pendingPreloadCard == this)
            {
                CancelPendingPreload();
            }
            if (pendingMarqueeCard == this)
            {
                CancelPendingMarquee();
            }
            if (type == DisposeTypes.Explicit)
            {
                StopTitleMarquee();
            }
            if (zoom != null)
            {
                zoom.Stop();
                zoom.Dispose();
                zoom = null;
            }
            if (shiftAnim != null)
            {
                shiftAnim.Stop();
                shiftAnim.Dispose();
                shiftAnim = null;
            }
            base.Dispose(type);
        }

        private void ApplyFocusColors()
        {
            Color infoColor = focused ? Theme.CardInfoFocused : Theme.CardInfo;
            info.BackgroundColor = infoColor;
            if (Filled)
            {
                title.TextColor = focused ? Theme.CardTextFocused : Theme.Text;
                meta.TextColor = focused ? Theme.CardTextFocused : Theme.TextDim;
                channel.TextColor = focused ? Theme.CardTextFocused : Theme.TextDim;
                SyncTitleMarquee();
            }
        }

        private bool TitleOverflows() =>
            !string.IsNullOrEmpty(Item?.Title)
            && Item.Title.Length > (int)((width - 24) / (Theme.BodySize * 0.56f));

        private void StopTitleMarquee()
        {
            if (title == null || !titleMarqueeActive)
            {
                return;
            }
            titleMarqueeActive = false;
            title.AutoScrollStopMode = AutoScrollStopMode.Immediate;
            title.EnableAutoScroll = false;
            title.Ellipsis = true;
        }

        private void SyncTitleMarquee()
        {
            if (title == null)
            {
                return;
            }
            if (focused && Shown && Filled && TitleOverflows())
            {
                if (!titleMarqueeActive)
                {
                    ScheduleTitleMarquee(this);
                }
            }
            else
            {
                if (pendingMarqueeCard == this)
                {
                    CancelPendingMarquee();
                }
                StopTitleMarquee();
            }
        }

        // Card-recycling helpers for FeedGrid and FeedRow: keep cards whose video is still in the new feed.
        internal static Dictionary<string, Card> IndexById(IEnumerable<Card> list)
        {
            var d = new Dictionary<string, Card>();
            foreach (Card c in list)
            {
                string id = c.Item.Id ?? "";
                if (d.TryGetValue(id, out Card twin))
                {
                    twin.GetParent()?.Remove(twin);
                    twin.Dispose();
                }
                d[id] = c;
            }
            return d;
        }

        internal static Card Take(Dictionary<string, Card> pool, VideoItem item)
        {
            string id = item.Id ?? "";
            if (!pool.TryGetValue(id, out Card card))
            {
                return null;
            }
            pool.Remove(id);
            card.Rebind(item);
            return card;
        }

        internal static void Drop(Dictionary<string, Card> pool)
        {
            foreach (Card c in pool.Values)
            {
                c.GetParent()?.Remove(c);
                c.Dispose();
            }
        }
    }
}
