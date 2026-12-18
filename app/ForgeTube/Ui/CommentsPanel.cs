using System;
using System.Collections.Generic;
using System.Threading.Tasks;
using ForgeTube.Data;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;
using static ForgeTube.I18n;

namespace ForgeTube.Ui
{
    // 30% left split-screen comments panel using native Tizen.NUI components.
    // Focus stays inside the panel until closed with Back (XF86Back / Escape).
    public class CommentsPanel : View
    {
        public const int PanelWidth = 576;   // 30% of 1920
        public const int PanelHeight = 1080;
        private const int Pad = 20;
        private const int ContentWidth = PanelWidth - 2 * Pad;
        private const int HeaderH = 64;
        private const int ViewportTop = HeaderH + 8;
        private const int ViewportHeight = PanelHeight - ViewportTop;
        private const int CommentLines = 4;
        private const int MaxComments = 300;
        private const int MaxEntries = 500;
        private const int ReplyIndent = 30;
        private const int ToolH = 36;
        private const int MaxCommentLength = 10000;
        private const int AvatarSize = 36;
        private const int TextX = AvatarSize + 12;
        private const float BodyFont = Theme.SmallSize + 1;   // 20f
        private const float MetaFont = Theme.SmallSize - 2;   // 17f
        private const float LineFactor = 1.32f;

        private enum Mode { Comments, Description, Chapters }
        private enum Part { Sort, Form, Comment }
        private enum Tool { Like, Dislike, Reply, Replies }

        private class ChapterEntry
        {
            public VideoChapter Chapter;
            public View Root, TimeBadge;
            public TextLabel TimeLabel, TitleLabel;
            public float Top, Height;
        }

        private class ToolButton
        {
            public Tool Kind;
            public View Pill;
            public ImageView Icon;
            public TextLabel Label;
        }

        private class Entry
        {
            public Comment Comment;
            public Entry Parent;
            public readonly List<Entry> Children = new List<Entry>();
            public readonly List<ToolButton> Tools = new List<ToolButton>();
            public string MoreToken = "";
            public int Indent;
            public bool RepliesOpen, RepliesLoading, Voting;
            public View View, Highlight;
            public TextLabel Text, More;
            public View Toolbar;
            public bool Expanded, Truncated;
            public float Top, Height, Y;
        }

        public bool EntryOpen => entry != null;
        public Action<string> Toast;

        private readonly string videoId;
        private readonly View overlayHost;
        private readonly View sortButton, content;
        private readonly TextLabel countLabel, sortLabel, status;
        private readonly ImageView sortIcon;
        private readonly View form, formLine;
        private readonly ImageView formAvatar;
        private readonly TextLabel formLabel;
        private readonly View list;
        private readonly View descView;
        private readonly TextLabel descTitleLabel, descMetaLabel, descBodyLabel;
        private readonly View chaptersView;
        private readonly List<ChapterEntry> chapterEntries = new List<ChapterEntry>();
        private readonly List<Entry> entries = new List<Entry>();

        private Mode mode = Mode.Comments;
        private int chapterFocusIndex;
        private int activeChapterIndex = -1;
        private Action<long> onSelectChapter;
        private string commentsTitle = T("Comments");
        private float scrollY;
        private Animation scrollAnim, openAnim, closeAnim;
        private bool panelOpen;
        private float formTop, listTop, total;
        private int focusIndex;   // 0 sort, 1 form, 2.. comments
        private bool started, loading, newest, disabled;
        private int generation;
        private string continuation = "", sortTop = "", sortNewest = "", createParams = "";
        private string draft = "";
        private TextEntry entry;
        private Entry replyTarget;
        private int toolIndex = -1;
        private Entry painted;
        private bool posting;
        private bool closed;
        private readonly YouTube.AsyncScope scope = new YouTube.AsyncScope();
        private bool signedIn;
        private static readonly Color FocusedToolIconColor = new Color(0.16f, 0.16f, 0.16f, 1f);
        private static readonly Color SortIdleBg = new Color(1, 1, 1, 0.10f);
        private static readonly Color FormFocusBg = new Color(1, 1, 1, 0.08f);
        private static readonly Color ChapterBadgeBg = new Color(0.22f, 0.58f, 1.0f, 0.20f);
        private static readonly Color ChapterBadgeActiveBg = new Color(0.22f, 0.58f, 1.0f, 0.35f);
        private static readonly Color ChapterBadgeFocusedBg = new Color(0.14f, 0.46f, 0.92f, 1.0f);
        private static readonly Color ChapterBadgeText = new Color(0.48f, 0.76f, 1.0f, 1.0f);
        private static readonly Color ChapterActiveRowBg = new Color(1f, 1f, 1f, 0.06f);

        private static string myPhoto, myHandle;

        public static void ClearAccountCache()
        {
            myPhoto = null;
            myHandle = null;
        }

        private bool HasComments => started && !disabled;
        private int LastIndex => HasComments ? 1 + entries.Count : 0;

        public CommentsPanel(string videoId, View overlayHost)
        {
            this.videoId = videoId;
            this.overlayHost = overlayHost;
            Size = new Size(PanelWidth, PanelHeight);
            Position = new Position(1920 - PanelWidth, 0);
            BackgroundColor = new Color(0.08f, 0.08f, 0.10f, 0.96f);

            // Left border separating video (70%) from side panel (30%).
            Add(new View
            {
                BackgroundColor = Theme.PanelLine,
                Size = new Size(1, PanelHeight),
                Position = new Position(0, 0),
            });

            var header = new View { Size = new Size(PanelWidth, HeaderH), Position = new Position(0, 0) };
            Add(header);
            countLabel = Widgets.Bold(Widgets.Label(T("Comments"), Theme.BodySize + 2, Theme.Text, 320, HeaderH));
            countLabel.VerticalAlignment = VerticalAlignment.Center;
            countLabel.Position = new Position(Pad, 4);
            header.Add(countLabel);

            sortButton = Widgets.Rounded(new Color(1, 1, 1, 0.1f), 170, 42, 21);
            sortButton.Position = new Position(PanelWidth - Pad - 170, 14);
            header.Add(sortButton);
            sortIcon = Widgets.Icon("view_list", 24);
            sortIcon.Position = new Position(12, 9);
            sortButton.Add(sortIcon);
            sortLabel = Widgets.Label("", MetaFont, Theme.Text, 120, 42);
            sortLabel.VerticalAlignment = VerticalAlignment.Center;
            sortLabel.Position = new Position(42, 0);
            sortButton.Add(sortLabel);

            Add(new View
            {
                BackgroundColor = Theme.PanelLine,
                Size = new Size(ContentWidth, 1),
                Position = new Position(Pad, HeaderH + 4),
            });

            var clip = new View
            {
                Position = new Position(0, ViewportTop),
                Size = new Size(PanelWidth, ViewportHeight),
                ClippingMode = ClippingModeType.ClipToBoundingBox,
            };
            Add(clip);

            content = new View { Size = new Size(PanelWidth, ViewportHeight) };
            clip.Add(content);

            form = new View { Size = new Size(ContentWidth, 56), Position = new Position(Pad, 12) };
            Widgets.Round(form, 12);
            content.Add(form);
            formAvatar = Widgets.Round(new ImageView { Size = new Size(AvatarSize, AvatarSize), Position = new Position(8, 10), BackgroundColor = Theme.SurfaceHigh }, AvatarSize / 2);
            form.Add(formAvatar);
            formLabel = Widgets.Label("", BodyFont, Theme.TextDim, ContentWidth - 64, 48);
            formLabel.VerticalAlignment = VerticalAlignment.Center;
            formLabel.Position = new Position(56, 2);
            form.Add(formLabel);
            formLine = new View { Size = new Size(ContentWidth - 64, 2), Position = new Position(56, 52), BackgroundColor = Theme.TextMuted };
            form.Add(formLine);

            status = Widgets.Label("", BodyFont, Theme.TextDim, ContentWidth, 44);
            status.PositionX = Pad;
            content.Add(status);

            list = new View { Size = new Size(ContentWidth, 10), PositionX = Pad };
            content.Add(list);

            descView = new View { Size = new Size(ContentWidth, 10), Position = new Position(Pad, 12) };
            descTitleLabel = Widgets.Bold(Widgets.Label("", BodyFont + 2, Theme.Text, ContentWidth, 10));
            descTitleLabel.MultiLine = true;
            descTitleLabel.Ellipsis = false;
            descTitleLabel.VerticalAlignment = VerticalAlignment.Top;
            descView.Add(descTitleLabel);
            descMetaLabel = Widgets.Label("", MetaFont, Theme.TextDim, ContentWidth, 28);
            descView.Add(descMetaLabel);
            descBodyLabel = Widgets.Label("", BodyFont, Theme.Text, ContentWidth, 10);
            descBodyLabel.MultiLine = true;
            descBodyLabel.Ellipsis = false;
            descBodyLabel.VerticalAlignment = VerticalAlignment.Top;
            descView.Add(descBodyLabel);
            descView.Hide();
            content.Add(descView);

            chaptersView = new View { Size = new Size(ContentWidth, 10), Position = new Position(Pad, 12) };
            chaptersView.Hide();
            content.Add(chaptersView);

            UpdateSortLabel();
            ArrangeParts();
            Hide();
        }

        private void ShowAnimated()
        {
            bool wasOpen = panelOpen;
            panelOpen = true;
            closeAnim?.Stop();
            if (!wasOpen || !Visibility)
            {
                openAnim = Widgets.SlideFadeIn(this, 1920 - PanelWidth, 0, 48, 0, openAnim, 180);
            }
            else
            {
                Show();
            }
        }

        public void Open()
        {
            if (closed)
            {
                closed = false;
                started = false;
                loading = false;
                disabled = false;
                continuation = "";
            }
            mode = Mode.Comments;
            countLabel.Text = commentsTitle;
            descView.Hide();
            chaptersView.Hide();
            list.Show();
            Widgets.SetVisible(sortButton, !disabled && (sortTop.Length > 0 || sortNewest.Length > 0));
            UpdateForm();
            ShowAnimated();
            Begin();
            focusIndex = 0;
            toolIndex = -1;
            scrollY = 0;
            content.PositionY = 0;
            ArrangeParts();
            Refresh();
        }

        public void OpenDescription(string videoTitle, string metaLine, string description)
        {
            CloseEntry();
            mode = Mode.Description;
            countLabel.Text = T("Description");
            sortButton.Hide();
            form.Hide();
            status.Hide();
            list.Hide();
            chaptersView.Hide();
            descView.Show();

            int titleChars = Widgets.CharsPerLine(ContentWidth, BodyFont + 2);
            List<string> titleLines = Widgets.WrapLines(videoTitle ?? "", titleChars);
            descTitleLabel.Text = string.Join("\n", titleLines);
            float titleH = Math.Max(1, titleLines.Count) * (BodyFont + 2) * LineFactor + 6;
            descTitleLabel.SizeHeight = titleH;
            descTitleLabel.PositionY = 0;

            float y = titleH + 8;
            if (!string.IsNullOrEmpty(metaLine))
            {
                descMetaLabel.Text = metaLine;
                descMetaLabel.PositionY = y;
                descMetaLabel.Show();
                y += 36;
            }
            else
            {
                descMetaLabel.Hide();
            }

            string bodyText = !string.IsNullOrWhiteSpace(description) ? description.Trim() : T("No description.");
            int bodyChars = Widgets.CharsPerLine(ContentWidth, BodyFont);
            List<string> bodyLines = Widgets.WrapLines(bodyText, bodyChars);
            descBodyLabel.Text = string.Join("\n", bodyLines);
            descBodyLabel.TextColor = !string.IsNullOrWhiteSpace(description) ? Theme.Text : Theme.TextDim;
            float bodyH = Math.Max(1, bodyLines.Count) * BodyFont * LineFactor + 12;
            descBodyLabel.SizeHeight = bodyH;
            descBodyLabel.PositionY = y;

            float descHeight = y + bodyH + 24;
            descView.SizeHeight = descHeight;
            total = descHeight + 24;
            content.SizeHeight = Math.Max(ViewportHeight, total);
            scrollY = 0;
            content.PositionY = 0;
            ShowAnimated();
        }

        public void OpenChapters(IReadOnlyList<VideoChapter> items, long currentPosMs, Action<long> onSelect)
        {
            CloseEntry();
            mode = Mode.Chapters;
            countLabel.Text = T("Chapters");
            sortButton.Hide();
            form.Hide();
            status.Hide();
            list.Hide();
            descView.Hide();
            ClearChapters();
            onSelectChapter = onSelect;

            if (items != null && items.Count > 0)
            {
                activeChapterIndex = 0;
                for (int i = 0; i < items.Count; i++)
                {
                    if (items[i].StartMs <= currentPosMs)
                    {
                        activeChapterIndex = i;
                    }
                    else
                    {
                        break;
                    }
                }
            }
            else
            {
                activeChapterIndex = -1;
            }
            chapterFocusIndex = Math.Max(0, activeChapterIndex);

            bool anyHours = false;
            if (items != null)
            {
                for (int i = 0; i < items.Count; i++)
                {
                    if (items[i].StartMs >= 3_600_000)
                    {
                        anyHours = true;
                        break;
                    }
                }
            }
            int badgeW = anyHours ? 104 : 82;
            int titleX = 12 + badgeW + 14;
            int titleW = ContentWidth - titleX - 12;
            int titleChars = Widgets.CharsPerLine(titleW, BodyFont - 1);

            float y = 0;
            if (items != null)
            {
                for (int i = 0; i < items.Count; i++)
                {
                    VideoChapter ch = items[i];
                    List<string> lines = Widgets.WrapLines(ch.Title ?? "", titleChars);
                    int shownCount = Math.Min(2, Math.Max(1, lines.Count));
                    string wrapped = lines.Count <= 2
                        ? string.Join("\n", lines)
                        : lines[0] + "\n" + lines[1] + "…";
                    float textH = shownCount * (BodyFont - 1) * LineFactor;
                    int rowH = Math.Max(54, (int)Math.Ceiling(textH) + 20);

                    var row = Widgets.Rounded(Color.Transparent, ContentWidth, rowH, 12);
                    row.Position = new Position(0, y);

                    var badge = Widgets.Rounded(ChapterBadgeBg, badgeW, 32, 8);
                    badge.Position = new Position(12, (rowH - 32) / 2);
                    var timeLabel = Widgets.Bold(Widgets.Label(FormatChapterTime(ch.StartMs), MetaFont, ChapterBadgeText, badgeW, 32));
                    timeLabel.HorizontalAlignment = HorizontalAlignment.Center;
                    timeLabel.VerticalAlignment = VerticalAlignment.Center;
                    badge.Add(timeLabel);
                    row.Add(badge);

                    var titleLabel = Widgets.Label(wrapped, BodyFont - 1, Theme.Text, titleW, rowH - 12);
                    titleLabel.MultiLine = shownCount > 1;
                    titleLabel.Ellipsis = true;
                    titleLabel.VerticalAlignment = VerticalAlignment.Center;
                    titleLabel.Position = new Position(titleX, 6);
                    row.Add(titleLabel);

                    chaptersView.Add(row);
                    chapterEntries.Add(new ChapterEntry
                    {
                        Chapter = ch,
                        Root = row,
                        TimeBadge = badge,
                        TimeLabel = timeLabel,
                        TitleLabel = titleLabel,
                        Top = 12 + y,
                        Height = rowH,
                    });
                    y += rowH + 6;
                }
            }

            chaptersView.SizeHeight = y;
            chaptersView.Show();
            total = 12 + y + 24;
            content.SizeHeight = Math.Max(ViewportHeight, total);

            if (scrollAnim != null)
            {
                scrollAnim.Stop();
            }
            if (chapterFocusIndex >= 0 && chapterFocusIndex < chapterEntries.Count)
            {
                ChapterEntry sel = chapterEntries[chapterFocusIndex];
                float targetY = sel.Top - (ViewportHeight - sel.Height) / 2f;
                scrollY = Math.Max(0, Math.Min(MaxScroll, targetY));
            }
            else
            {
                scrollY = 0;
            }
            content.PositionY = -scrollY;
            PaintChapters();
            ShowAnimated();
        }

        private void ClearChapters()
        {
            foreach (ChapterEntry ce in chapterEntries)
            {
                chaptersView.Remove(ce.Root);
                ce.Root.Dispose();
            }
            chapterEntries.Clear();
            onSelectChapter = null;
        }

        private static string FormatChapterTime(long ms)
        {
            var t = TimeSpan.FromMilliseconds(Math.Max(0, ms));
            return t.TotalHours >= 1 ? t.ToString(@"h\:mm\:ss") : t.ToString(@"m\:ss");
        }

        private void PaintChapters()
        {
            for (int i = 0; i < chapterEntries.Count; i++)
            {
                ChapterEntry ce = chapterEntries[i];
                bool focused = i == chapterFocusIndex;
                bool active = i == activeChapterIndex;
                ce.Root.BackgroundColor = focused ? Theme.CardInfoFocused
                                        : active ? ChapterActiveRowBg
                                        : Color.Transparent;
                ce.TitleLabel.TextColor = focused ? Theme.CardTextFocused : Theme.Text;
                ce.TimeBadge.BackgroundColor = focused ? ChapterBadgeFocusedBg
                                             : active ? ChapterBadgeActiveBg
                                             : ChapterBadgeBg;
                ce.TimeLabel.TextColor = focused ? Color.White : ChapterBadgeText;
            }
        }

        private void RevealChapter(int direction)
        {
            if (chapterFocusIndex < 0 || chapterFocusIndex >= chapterEntries.Count)
            {
                return;
            }
            ChapterEntry ce = chapterEntries[chapterFocusIndex];
            float top = ce.Top;
            float bottom = ce.Top + ce.Height;
            const float margin = 20;
            if (bottom - top > ViewportHeight - 2 * margin)
            {
                scrollY = direction > 0 ? top - margin : bottom - ViewportHeight + margin;
            }
            else if (top - margin < scrollY)
            {
                scrollY = top - margin;
            }
            else if (bottom + margin > scrollY + ViewportHeight)
            {
                scrollY = bottom + margin - ViewportHeight;
            }
            scrollY = Math.Max(0, Math.Min(MaxScroll, scrollY));
            scrollAnim = Widgets.Slide(content, 0, -scrollY, scrollAnim, 160);
        }

        public void ClosePanel()
        {
            if (closed)
            {
                return;
            }
            CloseEntry();
            panelOpen = false;
            openAnim?.Stop();
            closeAnim = Widgets.SlideFadeOut(this, 48, 0, closeAnim, 135, () =>
            {
                if (!panelOpen)
                {
                    Hide();
                }
            });
            if (entries.Count > 30)
            {
                generation++;
                loading = false;
                started = false;
                continuation = "";
                ClearEntries();
            }
        }

        public void Close()
        {
            closed = true;
            panelOpen = false;
            generation++;
            scope.Dispose();
            CloseEntry();
            if (scrollAnim != null)
            {
                scrollAnim.Stop();
                scrollAnim.Dispose();
                scrollAnim = null;
            }
            if (openAnim != null)
            {
                openAnim.Stop();
                openAnim.Dispose();
                openAnim = null;
            }
            if (closeAnim != null)
            {
                closeAnim.Stop();
                closeAnim.Dispose();
                closeAnim = null;
            }
            ClearEntries();
            ClearChapters();
        }

        protected override void Dispose(DisposeTypes type)
        {
            if (type == DisposeTypes.Explicit)
            {
                Close();
            }
            base.Dispose(type);
        }

        private void Begin()
        {
            if (started)
            {
                return;
            }
            started = true;
            signedIn = YouTube.SignedIn();
            UpdateForm();
            ShowStatus(T("Loading comments…"));
            ArrangeParts();
            UiGuard.Fire("CommentsPanel.LoadPage", () => LoadPage(""));
            if (signedIn && myPhoto == null)
            {
                UiGuard.Fire("CommentsPanel.LoadAccount", LoadAccount);
            }
        }

        private async Task LoadAccount()
        {
            AccountInfo a = await YouTube.Account(scope);
            if (closed || a.Error != null)
            {
                return;
            }
            myPhoto = a.Photo ?? "";
            myHandle = a.Handle ?? a.Name ?? "";
            UpdateForm();
        }

        private async Task LoadPage(string token)
        {
            loading = true;
            int gen = generation;
            CommentPage page = await YouTube.Comments(videoId, token, scope);
            if (gen != generation || closed)
            {
                return;
            }
            loading = false;
            if (page.Error != null)
            {
                Tizen.Log.Warn("forgetube", "comments: " + page.Error);
                if (entries.Count == 0)
                {
                    ShowStatus(T("Comments unavailable"));
                }
                continuation = "";
                ArrangeParts();
                return;
            }
            if (page.Disabled)
            {
                disabled = true;
                form.Hide();
                sortButton.Hide();
                ShowStatus(T("Comments are turned off."));
                focusIndex = 0;
                ArrangeParts();
                Refresh();
                return;
            }
            if (page.Count.Length > 0)
            {
                commentsTitle = T("{0} comments", page.Count);
                if (mode == Mode.Comments)
                {
                    countLabel.Text = commentsTitle;
                }
            }
            if (page.SortTop.Length > 0) sortTop = page.SortTop;
            if (page.SortNewest.Length > 0) sortNewest = page.SortNewest;
            if (page.CreateParams.Length > 0) createParams = page.CreateParams;
            Widgets.SetVisible(sortButton, mode == Mode.Comments && (sortTop.Length > 0 || sortNewest.Length > 0));
            continuation = page.Continuation;
            foreach (Comment c in page.Items)
            {
                if (entries.Count >= MaxComments)
                {
                    continuation = "";
                    break;
                }
                AddEntry(c, entries.Count, null);
            }
            if (entries.Count == 0)
            {
                ShowStatus(T("No comments yet."));
            }
            else
            {
                status.Hide();
            }
            ArrangeParts();
            Refresh();
        }

        private void ToggleSort()
        {
            string token = newest ? sortTop : sortNewest;
            if (token.Length == 0 || loading)
            {
                return;
            }
            newest = !newest;
            UpdateSortLabel();
            generation++;
            ClearEntries();
            continuation = "";
            ShowStatus(T("Loading comments…"));
            ArrangeParts();
            Refresh();
            UiGuard.Fire("CommentsPanel.LoadPage", () => LoadPage(token));
        }

        private void UpdateSortLabel() => sortLabel.Text = newest ? T("Newest") : T("Top");

        private void MaybeLoadMore()
        {
            if (HasComments && !loading && continuation.Length > 0 && entries.Count < MaxComments && focusIndex >= entries.Count - 4)
            {
                string token = continuation;
                continuation = "";
                UiGuard.Fire("CommentsPanel.LoadPage", () => LoadPage(token));
            }
        }

        private void ClearEntries()
        {
            foreach (Entry e in entries)
            {
                // Collapsed replies live in e.Children (unparented from list); dispose them too.
                foreach (Entry child in e.Children)
                {
                    if (child.View != null)
                    {
                        list.Remove(child.View);
                        child.View.Dispose();
                        child.View = null;
                    }
                }
                e.Children.Clear();
                if (e.View != null)
                {
                    list.Remove(e.View);
                    e.View.Dispose();
                    e.View = null;
                }
            }
            entries.Clear();
            painted = null;
        }

        private void ShowStatus(string text)
        {
            status.Text = text;
            status.Show();
        }

        private void UpdateForm()
        {
            if (!signedIn)
            {
                form.Hide();
                return;
            }
            form.Show();
            if (!string.IsNullOrEmpty(myPhoto))
            {
                Widgets.RoundedImage(formAvatar, myPhoto, AvatarSize / 2, AvatarSize, AvatarSize);
            }
            formLabel.Text = draft.Length > 0 ? draft : T("Add a comment…");
            formLabel.TextColor = draft.Length > 0 ? Theme.Text : Theme.TextDim;
        }

        private Entry AddEntry(Comment c, int at, Entry parent, int indent = 0)
        {
            var e = new Entry
            {
                Comment = c,
                Parent = parent,
                Indent = indent,
            };
            MeasureEntry(e);
            entries.Insert(at, e);
            parent?.Children.Add(e);
            return e;
        }

        // Computes comment layout height purely in managed code so off-screen entries need zero DALi views.
        private void MeasureEntry(Entry e)
        {
            if (e.Comment == null)
            {
                return;
            }
            float y = 4;
            if (e.Comment.Pinned)
            {
                y += 22;
            }
            y += 26;
            e.Top = y;
            int perLine = Widgets.CharsPerLine(ContentWidth - TextX - e.Indent - 12, BodyFont);
            List<string> lines = Widgets.WrapLines(e.Comment.Text, perLine);
            e.Truncated = lines.Count > CommentLines;
            int shown = e.Expanded || !e.Truncated ? lines.Count : CommentLines;
            float textH = Math.Max(1, shown) * BodyFont * LineFactor;
            float endY = e.Top + textH + 4 + (e.Truncated ? 28 : 0);
            e.Height = endY + 2 + ToolH + 12;
        }

        private void MaterializeEntry(Entry e)
        {
            if (e.View != null || e.Comment == null)
            {
                return;
            }
            Comment c = e.Comment;
            int x = e.Indent;
            int w = ContentWidth - x;
            var view = new View { Size = new Size(w, e.Height), PositionX = x, PositionY = e.Y };
            var highlight = Widgets.Rounded(SortIdleBg, w + 12, Math.Max(80, (int)Math.Ceiling(e.Height)), 12);
            highlight.Position = new Position(-6, -4);
            highlight.Hide();
            view.Add(highlight);

            var avatar = Widgets.Round(new ImageView
            {
                Size = new Size(AvatarSize, AvatarSize),
                Position = new Position(0, 6),
                BackgroundColor = Theme.SurfaceHigh,
            }, AvatarSize / 2);
            view.Add(avatar);

            float y = 4;
            if (c.Pinned)
            {
                var pinned = Widgets.Label(T("Pinned"), MetaFont - 1, Theme.TextDim, w - TextX, 20);
                pinned.Position = new Position(TextX, y);
                view.Add(pinned);
                y += 22;
            }

            string who = (c.Author.Length > 0 ? c.Author : T("Unknown")) + (c.Published.Length > 0 ? "  ·  " + c.Published : "");
            TextLabel author = Widgets.Label(who, MetaFont, c.Creator ? Theme.Text : Theme.TextDim, w - TextX, 24);
            if (c.Creator)
            {
                author.BackgroundColor = Theme.SurfaceHigh;
                Widgets.Round(author, 10);
                author.SizeWidth = Math.Min(w - TextX, Widgets.EstimateTextWidth(who, MetaFont) + 20);
                author.Text = "  " + who + "  ";
            }
            author.Position = new Position(TextX, y);
            view.Add(author);
            y += 26;

            var body = Widgets.Label("", BodyFont, Theme.Text, w - TextX, 10);
            body.MultiLine = true;
            body.Ellipsis = false;
            body.VerticalAlignment = VerticalAlignment.Top;
            body.Position = new Position(TextX, y);
            view.Add(body);

            TextLabel more = Widgets.Bold(Widgets.Label("", MetaFont, Theme.TextDim, 220, 26));
            more.PositionX = TextX;
            more.Hide();
            view.Add(more);

            var toolbar = new View { Size = new Size(w - TextX, ToolH), PositionX = TextX };
            view.Add(toolbar);

            e.View = view;
            e.Highlight = highlight;
            e.Text = body;
            e.More = more;
            e.Toolbar = toolbar;
            e.Top = y;
            BuildTools(e);
            FillEntry(e);
            if (!string.IsNullOrEmpty(c.Avatar))
            {
                Widgets.RoundedImage(avatar, c.Avatar, AvatarSize / 2, AvatarSize, AvatarSize);
            }
            list.Add(view);
        }

        private void DematerializeEntry(Entry e)
        {
            if (e.View == null || e.Comment == null)
            {
                return;
            }
            if (painted == e)
            {
                painted = null;
            }
            list.Remove(e.View);
            e.View.Dispose();
            e.View = null;
            e.Highlight = null;
            e.Text = null;
            e.More = null;
            e.Toolbar = null;
            e.Tools.Clear();
        }

        private void BuildTools(Entry e)
        {
            if (e.Toolbar == null)
            {
                return;
            }
            foreach (ToolButton tb in e.Tools)
            {
                e.Toolbar.Remove(tb.Pill);
                tb.Pill.Dispose();
            }
            e.Tools.Clear();
            int x = 0;
            x = AddTool(e, Tool.Like, "thumb_up", e.Comment.Likes, x);
            x = AddTool(e, Tool.Dislike, "thumb_down", "", x);
            if (signedIn)
            {
                x = AddTool(e, Tool.Reply, null, T("Reply"), x);
            }
            if (e.Parent == null && e.Comment.ReplyToken.Length > 0)
            {
                string label = e.RepliesOpen ? T("Hide replies")
                             : e.Comment.Replies.Length > 0 ? T("{0} replies", e.Comment.Replies)
                             : T("Replies");
                AddTool(e, Tool.Replies, null, label, x);
            }
            PaintTools(e, painted == e ? toolIndex : -1);
        }

        private int AddTool(Entry e, Tool kind, string icon, string text, int x)
        {
            var t = new ToolButton { Kind = kind, Pill = Widgets.Rounded(Color.Transparent, 36, ToolH, ToolH / 2) };
            t.Pill.Position = new Position(x, 0);
            int innerX = 8;
            if (icon != null)
            {
                t.Icon = Widgets.Icon(icon, 18);
                t.Icon.Position = new Position(innerX, (ToolH - 18) / 2);
                t.Pill.Add(t.Icon);
                innerX += 24;
            }
            if (!string.IsNullOrEmpty(text))
            {
                float wText = Widgets.EstimateTextWidth(text, MetaFont) + 10;
                t.Label = Widgets.Label(text, MetaFont, Theme.Text, (int)Math.Ceiling(wText), ToolH);
                t.Label.VerticalAlignment = VerticalAlignment.Center;
                t.Label.Position = new Position(innerX, 0);
                t.Pill.Add(t.Label);
                innerX += (int)Math.Ceiling(wText);
            }
            int w = Math.Max(ToolH, innerX + 6);
            t.Pill.SizeWidth = w;
            e.Toolbar.Add(t.Pill);
            e.Tools.Add(t);
            return x + w + 4;
        }

        private static void PaintTools(Entry e, int selected)
        {
            for (int i = 0; i < e.Tools.Count; i++)
            {
                ToolButton t = e.Tools[i];
                bool on = i == selected;
                bool active = t.Kind == Tool.Like ? e.Comment.Liked : t.Kind == Tool.Dislike && e.Comment.Disliked;
                t.Pill.BackgroundColor = on ? Theme.CardInfoFocused : Color.Transparent;
                if (t.Icon != null)
                {
                    t.Icon.Color = on ? FocusedToolIconColor : active ? Theme.Accent : Color.White;
                }
                if (t.Label != null)
                {
                    t.Label.TextColor = on ? Theme.CardTextFocused : Theme.Text;
                }
            }
        }

        private void FillEntry(Entry e)
        {
            if (e.View == null)
            {
                MeasureEntry(e);
                return;
            }
            float textTop = e.Top;
            int perLine = Widgets.CharsPerLine(ContentWidth - TextX - e.Indent - 12, BodyFont);
            List<string> lines = Widgets.WrapLines(e.Comment.Text, perLine);
            e.Truncated = lines.Count > CommentLines;
            int shown = e.Expanded || !e.Truncated ? lines.Count : CommentLines;
            e.Text.Text = shown == lines.Count ? string.Join("\n", lines) : string.Join("\n", lines.GetRange(0, shown));
            float textH = Math.Max(1, shown) * BodyFont * LineFactor;
            e.Text.SizeHeight = textH + 6;
            float y = textTop + textH + 4;
            if (e.Truncated)
            {
                e.More.Text = e.Expanded ? T("Show less") : T("Read more");
                e.More.PositionY = y;
                e.More.Show();
                y += 28;
            }
            else
            {
                e.More.Hide();
            }
            e.Toolbar.PositionY = y + 2;
            e.Height = y + 2 + ToolH + 12;
            e.View.SizeHeight = e.Height;
            e.Highlight.SizeHeight = e.Height;
        }

        private void ArrangeParts()
        {
            float y = 12;
            formTop = y;
            form.PositionY = y;
            if (form.Visibility)
            {
                y += 66;
            }
            status.PositionY = y;
            if (status.Visibility)
            {
                y += 48;
            }
            listTop = y;
            list.PositionY = y;
            float cy = 0;
            foreach (Entry e in entries)
            {
                e.Y = cy;
                if (e.View != null)
                {
                    e.View.PositionY = cy;
                }
                cy += e.Height;
            }
            list.SizeHeight = cy;
            total = y + cy + 24;
            content.SizeHeight = Math.Max(ViewportHeight, total);
            UpdateViewport();
        }

        // Virtualizes comment view trees: only entries around the viewport are materialized in DALi.
        private void UpdateViewport()
        {
            float matTop = scrollY - ViewportHeight;
            float matBot = scrollY + 2 * ViewportHeight;
            float keepTop = scrollY - 2 * ViewportHeight;
            float keepBot = scrollY + 3 * ViewportHeight;
            Entry focused = FocusedEntry;
            foreach (Entry e in entries)
            {
                float top = listTop + e.Y;
                float bot = top + e.Height;
                bool inWindow = e == focused || (bot >= matTop && top <= matBot);
                if (inWindow)
                {
                    if (e.View == null && e.Comment != null)
                    {
                        MaterializeEntry(e);
                    }
                    if (e.View != null)
                    {
                        e.View.PositionY = e.Y;
                        Widgets.SetVisible(e.View, true);
                        if (e == focused && e.Highlight != null)
                        {
                            e.Highlight.Show();
                        }
                    }
                }
                else if (e.Comment != null && (bot < keepTop || top > keepBot))
                {
                    DematerializeEntry(e);
                }
                else if (e.View != null)
                {
                    Widgets.SetVisible(e.View, false);
                }
            }
        }

        private float MaxScroll => Math.Max(0, total - ViewportHeight);

        private Part PartOf(int index)
        {
            if (index == 0) return Part.Sort;
            if (index == 1) return Part.Form;
            return Part.Comment;
        }

        private Entry FocusedEntry => HasComments && focusIndex >= 2 && focusIndex - 2 < entries.Count ? entries[focusIndex - 2] : null;

        private (float top, float bottom) Bounds(int index)
        {
            switch (PartOf(index))
            {
                case Part.Sort:
                    return (0, 0);
                case Part.Form:
                    return (formTop, formTop + 56);
                default:
                    Entry e = entries[index - 2];
                    return (listTop + e.Y, listTop + e.Y + e.Height);
            }
        }

        private void Refresh()
        {
            bool sort = focusIndex == 0;
            sortButton.BackgroundColor = sort ? Theme.CardInfoFocused : SortIdleBg;
            sortLabel.TextColor = sort ? Theme.CardTextFocused : Theme.Text;
            sortIcon.Color = sort ? FocusedToolIconColor : Color.White;

            bool field = focusIndex == 1;
            formLine.BackgroundColor = field ? Theme.Text : Theme.TextMuted;
            formLine.SizeHeight = field ? 3 : 2;
            form.BackgroundColor = field ? FormFocusBg : Color.Transparent;

            Entry current = FocusedEntry;
            if (current != null && current.View == null && current.Comment != null)
            {
                MaterializeEntry(current);
            }
            for (int i = 0; i < entries.Count; i++)
            {
                if (entries[i].Highlight != null)
                {
                    Widgets.SetVisible(entries[i].Highlight, focusIndex == i + 2);
                }
            }
            if (painted != null && painted != current)
            {
                PaintTools(painted, -1);
            }
            if (current != null)
            {
                PaintTools(current, toolIndex);
            }
            painted = current;
        }

        private void Reveal(int direction)
        {
            (float top, float bottom) = Bounds(focusIndex);
            float margin = 20;
            if (bottom - top > ViewportHeight - 2 * margin)
            {
                scrollY = direction > 0 ? top - margin : bottom - ViewportHeight + margin;
            }
            else if (top - margin < scrollY)
            {
                scrollY = top - margin;
            }
            else if (bottom + margin > scrollY + ViewportHeight)
            {
                scrollY = bottom + margin - ViewportHeight;
            }
            scrollY = Math.Max(0, Math.Min(MaxScroll, scrollY));
            scrollAnim = Widgets.Slide(content, 0, -scrollY, scrollAnim, 160);
            UpdateViewport();
        }

        // Traps all focus inside the comments panel until Back / Escape is pressed.
        public bool Key(string key)
        {
            if (entry != null)
            {
                entry.Key(key);
                return true;
            }
            if (key == "XF86Back" || key == "Escape")
            {
                return false;
            }
            if (mode == Mode.Description)
            {
                if (key == "Down" && scrollY < MaxScroll)
                {
                    scrollY = Math.Min(MaxScroll, scrollY + 260);
                    scrollAnim = Widgets.Slide(content, 0, -scrollY, scrollAnim, 160);
                }
                else if (key == "Up" && scrollY > 0)
                {
                    scrollY = Math.Max(0, scrollY - 260);
                    scrollAnim = Widgets.Slide(content, 0, -scrollY, scrollAnim, 160);
                }
                return true;
            }
            if (mode == Mode.Chapters)
            {
                switch (key)
                {
                    case "Up":
                        if (chapterFocusIndex > 0)
                        {
                            chapterFocusIndex--;
                            PaintChapters();
                            RevealChapter(-1);
                        }
                        break;
                    case "Down":
                        if (chapterFocusIndex < chapterEntries.Count - 1)
                        {
                            chapterFocusIndex++;
                            PaintChapters();
                            RevealChapter(+1);
                        }
                        break;
                    case "Return":
                        if (chapterFocusIndex >= 0 && chapterFocusIndex < chapterEntries.Count)
                        {
                            long targetMs = chapterEntries[chapterFocusIndex].Chapter.StartMs;
                            onSelectChapter?.Invoke(targetMs);
                            return false;
                        }
                        break;
                }
                return true;
            }
            (float top, float bottom) = Bounds(focusIndex);
            switch (key)
            {
                case "Down":
                    if (focusIndex >= 1 && bottom + 20 > scrollY + ViewportHeight && scrollY < MaxScroll)
                    {
                        scrollY = Math.Min(Math.Min(MaxScroll, bottom + 20 - ViewportHeight), scrollY + 320);
                        scrollAnim = Widgets.Slide(content, 0, -scrollY, scrollAnim, 160);
                        break;
                    }
                    int nextFocus = focusIndex + 1;
                    if (nextFocus == 1 && !form.Visibility)
                    {
                        nextFocus = 2;
                    }
                    if (nextFocus <= LastIndex)
                    {
                        focusIndex = nextFocus;
                        toolIndex = -1;
                        Reveal(+1);
                        MaybeLoadMore();
                    }
                    break;
                case "Up":
                    if (focusIndex >= 1 && top - 20 < scrollY && scrollY > 0)
                    {
                        scrollY = Math.Max(Math.Max(0, top - 20), scrollY - 320);
                        scrollAnim = Widgets.Slide(content, 0, -scrollY, scrollAnim, 160);
                        break;
                    }
                    if (focusIndex > 0)
                    {
                        focusIndex--;
                        if (focusIndex == 1 && !form.Visibility)
                        {
                            focusIndex = 0;
                        }
                        toolIndex = -1;
                        Reveal(-1);
                    }
                    break;
                case "Left":
                case "Right":
                    if (FocusedEntry != null)
                    {
                        toolIndex = Math.Max(-1, Math.Min(FocusedEntry.Tools.Count - 1, toolIndex + (key == "Right" ? 1 : -1)));
                    }
                    break;
                case "Return":
                    Activate();
                    break;
            }
            Refresh();
            return true;
        }

        private void Activate()
        {
            switch (PartOf(focusIndex))
            {
                case Part.Sort:
                    ToggleSort();
                    break;
                case Part.Form:
                    OpenEntry();
                    break;
                case Part.Comment:
                    Entry e = entries[focusIndex - 2];
                    if (e.Comment == null)
                    {
                        LoadMoreReplies(e);
                    }
                    else if (toolIndex >= 0)
                    {
                        UseTool(e, e.Tools[toolIndex].Kind);
                    }
                    else if (e.Truncated)
                    {
                        e.Expanded = !e.Expanded;
                        FillEntry(e);
                        ArrangeParts();
                        Reveal(e.Expanded ? +1 : -1);
                    }
                    else if (e.Comment.ReplyToken.Length > 0)
                    {
                        ToggleReplies(e);
                    }
                    break;
            }
        }

        private void UseTool(Entry e, Tool kind)
        {
            switch (kind)
            {
                case Tool.Like:
                    ToggleVote(e, true);
                    break;
                case Tool.Dislike:
                    ToggleVote(e, false);
                    break;
                case Tool.Reply:
                    OpenEntry(e);
                    break;
                case Tool.Replies:
                    ToggleReplies(e);
                    break;
            }
        }

        private void ToggleVote(Entry e, bool like)
        {
            if (!YouTube.SignedIn())
            {
                Toast?.Invoke(T("Sign in to vote"));
                return;
            }
            if (e.Voting)
            {
                return;
            }
            bool wasLiked = e.Comment.Liked, wasDisliked = e.Comment.Disliked;
            string wasLikes = e.Comment.Likes;
            string action = like ? (wasLiked ? "unlike" : "like") : (wasDisliked ? "undislike" : "dislike");
            e.Comment.Liked = like && !wasLiked;
            e.Comment.Disliked = !like && !wasDisliked;
            e.Comment.Likes = AdjustLikes(wasLikes, (e.Comment.Liked ? 1 : 0) - (wasLiked ? 1 : 0));
            BuildTools(e);
            e.Voting = true;
            UiGuard.Fire("CommentsPanel.Vote", () => SendVote(e, action, wasLiked, wasDisliked, wasLikes));
        }

        private async Task SendVote(Entry e, string action, bool wasLiked, bool wasDisliked, string wasLikes)
        {
            int gen = generation;
            string error = await YouTube.CommentAction(videoId, e.Comment.Id, action, scope);
            if (gen != generation || closed)
            {
                return;
            }
            e.Voting = false;
            if (error != null)
            {
                Tizen.Log.Warn("forgetube", "comment vote: " + error);
                e.Comment.Liked = wasLiked;
                e.Comment.Disliked = wasDisliked;
                e.Comment.Likes = wasLikes;
                BuildTools(e);
                Toast?.Invoke(T("Action failed"));
            }
        }

        private static string AdjustLikes(string text, int delta)
        {
            if (delta == 0 || !int.TryParse(text, out int n))
            {
                return text;
            }
            n = Math.Max(0, n + delta);
            return n == 0 ? "" : n.ToString();
        }

        private void ToggleReplies(Entry e)
        {
            if (e.RepliesLoading)
            {
                return;
            }
            if (e.RepliesOpen)
            {
                e.RepliesOpen = false;
                RemoveChildren(e);
                BuildTools(e);
                ArrangeParts();
                return;
            }
            if (e.Children.Count > 0)
            {
                e.RepliesOpen = true;
                int at = entries.IndexOf(e) + 1;
                foreach (Entry r in e.Children)
                {
                    if (r.View != null)
                    {
                        list.Add(r.View);
                    }
                    entries.Insert(at++, r);
                }
                BuildTools(e);
                ArrangeParts();
                return;
            }
            string token = e.Comment.ReplyToken;
            if (token.Length == 0)
            {
                return;
            }
            e.RepliesLoading = true;
            UiGuard.Fire("CommentsPanel.LoadReplies", () => LoadReplies(e, token, null));
        }

        private void LoadMoreReplies(Entry row)
        {
            if (row.Parent.RepliesLoading || row.MoreToken.Length == 0)
            {
                return;
            }
            string token = row.MoreToken;
            row.Parent.RepliesLoading = true;
            ((TextLabel)row.View.GetChildAt(1)).Text = T("Loading…");
            UiGuard.Fire("CommentsPanel.LoadReplies", () => LoadReplies(row.Parent, token, row));
        }

        private async Task LoadReplies(Entry parent, string token, Entry moreRow)
        {
            int gen = generation;
            CommentPage page = await YouTube.Comments(videoId, token, scope);
            if (gen != generation || closed)
            {
                return;
            }
            parent.RepliesLoading = false;
            if (page.Error != null)
            {
                if (moreRow != null)
                {
                    ((TextLabel)moreRow.View.GetChildAt(1)).Text = T("Show more replies");
                }
                Toast?.Invoke(T("Replies unavailable"));
                return;
            }
            if (moreRow != null)
            {
                entries.Remove(moreRow);
                parent.Children.Remove(moreRow);
                list.Remove(moreRow.View);
                moreRow.View.Dispose();
            }
            parent.RepliesOpen = true;
            int at = entries.IndexOf(parent) + 1 + parent.Children.Count;
            foreach (Comment c in page.Items)
            {
                if (entries.Count >= MaxEntries)
                {
                    page.Continuation = "";
                    break;
                }
                AddEntry(c, at++, parent, ReplyIndent);
            }
            if (page.Continuation.Length > 0)
            {
                AddMoreRow(parent, at, page.Continuation);
            }
            focusIndex = Math.Min(focusIndex, LastIndex);
            if (focusIndex == 1 && !form.Visibility)
            {
                focusIndex = 0;
            }
            BuildTools(parent);
            ArrangeParts();
            Refresh();
        }

        private void AddMoreRow(Entry parent, int at, string token)
        {
            int w = ContentWidth - ReplyIndent;
            var view = new View { Size = new Size(w, 42), PositionX = ReplyIndent };
            var highlight = Widgets.Rounded(new Color(1, 1, 1, 0.10f), w + 12, 42, 12);
            highlight.Position = new Position(-6, 0);
            highlight.Hide();
            view.Add(highlight);
            TextLabel label = Widgets.Bold(Widgets.Label(T("Show more replies"), MetaFont, Theme.Text, w - 16, 42));
            label.VerticalAlignment = VerticalAlignment.Center;
            label.PositionX = 8;
            view.Add(label);
            var row = new Entry { Parent = parent, MoreToken = token, View = view, Highlight = highlight, Height = 42 };
            list.Add(view);
            entries.Insert(at, row);
            parent.Children.Add(row);
        }

        private void RemoveChildren(Entry parent)
        {
            foreach (Entry r in parent.Children)
            {
                entries.Remove(r);
                if (r.Comment != null)
                {
                    DematerializeEntry(r);
                }
                else if (r.View != null)
                {
                    list.Remove(r.View);
                }
            }
            if (painted != null && painted.Parent == parent)
            {
                painted = null;
            }
        }

        private void OpenEntry(Entry target = null)
        {
            if (entry != null)
            {
                return;
            }
            if (!YouTube.SignedIn())
            {
                Toast?.Invoke(T("Sign in to comment"));
                return;
            }
            if (target == null && createParams.Length == 0)
            {
                Toast?.Invoke(loading ? T("Loading comments…") : T("Comments can't be posted on this video"));
                return;
            }
            replyTarget = target;
            if (target == null)
            {
                entry = new TextEntry(T("Add a comment"), T("Add a comment…"), draft, MaxCommentLength);
            }
            else
            {
                string author = target.Comment.Author;
                string initial = target.Parent != null && author.Length > 0 ? author + " " : "";
                entry = new TextEntry(T("Reply to {0}", author.Length > 0 ? author : T("Unknown")), T("Add a reply…"), initial, MaxCommentLength);
            }
            entry.Done = text => UiGuard.Run("CommentsPanel.EntryDone", () => EntryDone(text));
            overlayHost.Add(entry);
        }

        private void EntryDone(string text)
        {
            if (text == null)
            {
                if (replyTarget == null)
                {
                    draft = entry.Text;
                }
                CloseEntry();
                return;
            }
            if (posting)
            {
                return;
            }
            UiGuard.Fire("CommentsPanel.Post", () => Post(text));
        }

        private void CloseEntry()
        {
            if (entry == null)
            {
                return;
            }
            overlayHost.Remove(entry);
            entry.Dispose();
            entry = null;
            replyTarget = null;
            UpdateForm();
            Refresh();
        }

        private async Task Post(string text)
        {
            Entry target = replyTarget;
            Entry thread = target?.Parent ?? target;
            posting = true;
            entry?.SetBusy(true);
            (Comment created, string error) = target == null
                ? await YouTube.PostComment(createParams, text, scope)
                : await YouTube.PostReply(videoId, thread.Comment.Id, text, scope);
            posting = false;
            if (closed)
            {
                return;
            }
            entry?.SetBusy(false);
            if (error != null)
            {
                Tizen.Log.Warn("forgetube", "post comment: " + error);
                Toast?.Invoke(T("Comment not posted: {0}", error));
                return;
            }
            if (target == null)
            {
                draft = "";
            }
            CloseEntry();
            Comment shown = created ?? new Comment { Author = myHandle ?? "", Avatar = myPhoto ?? "", Text = text };
            if (shown.Published.Length == 0)
            {
                shown.Published = T("just now");
            }
            if (string.IsNullOrEmpty(shown.Avatar) && !string.IsNullOrEmpty(myPhoto))
            {
                shown.Avatar = myPhoto;
            }
            status.Hide();
            int at = target == null ? 0 : Math.Max(0, entries.IndexOf(target) + 1);
            AddEntry(shown, at, thread, thread != null ? ReplyIndent : 0);
            if (thread != null)
            {
                thread.RepliesOpen = true;
                BuildTools(thread);
            }
            ArrangeParts();
            focusIndex = 2 + at;
            toolIndex = -1;
            Reveal(+1);
            Refresh();
            Toast?.Invoke(target == null ? T("Comment posted") : T("Reply posted"));
        }
    }
}
