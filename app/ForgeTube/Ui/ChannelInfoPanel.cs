using System;
using System.Collections.Generic;
using ForgeTube.Data;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;
using static ForgeTube.I18n;

namespace ForgeTube.Ui
{
    // 30% right-side channel info drawer (576 x 1080) matching CommentsPanel's layout and typography.
    // Displays channel name, created/joined date, total views, and scrollable description.
    public class ChannelInfoPanel : View
    {
        public const int PanelWidth = 576;   // 30% of 1920
        public const int PanelHeight = 1080;
        private const int Pad = 24;
        private const int ContentWidth = PanelWidth - 2 * Pad;
        private const int HeaderH = 68;
        private const int ViewportTop = HeaderH + 1;
        private const int ViewportHeight = PanelHeight - ViewportTop;
        private const float ScrollStep = 150f;
        private const float BodyFont = Theme.SmallSize + 1;   // 20f
        private const float LineFactor = 1.35f;

        private readonly View viewport, content, scrollTrack, scrollThumb;
        private readonly TextLabel statusLabel;
        private readonly List<View> dynamicViews = new List<View>();
        private float totalHeight;
        private float scrollY;
        private Animation scrollAnim, openAnim, closeAnim;
        private bool panelOpen;

        public ChannelInfoPanel()
        {
            Size = new Size(PanelWidth, PanelHeight);
            Position = new Position(1920 - PanelWidth, 0);
            BackgroundColor = new Color(0.08f, 0.08f, 0.10f, 0.96f);

            // 1px left divider separating the channel screen from the 30% drawer.
            Add(new View
            {
                BackgroundColor = Theme.PanelLine,
                Size = new Size(1, PanelHeight),
                Position = new Position(0, 0),
            });

            var header = new View { Size = new Size(PanelWidth, HeaderH), Position = new Position(0, 0) };
            Add(header);
            var heading = Widgets.Bold(Widgets.Label(T("About"), Theme.BodySize + 2, Theme.Text, ContentWidth, HeaderH));
            heading.VerticalAlignment = VerticalAlignment.Center;
            heading.Position = new Position(Pad, 0);
            header.Add(heading);

            Add(new View
            {
                BackgroundColor = Theme.PanelLine,
                Size = new Size(PanelWidth - 1, 1),
                Position = new Position(1, HeaderH),
            });

            viewport = new View
            {
                Size = new Size(PanelWidth, ViewportHeight),
                Position = new Position(0, ViewportTop),
                ClippingMode = ClippingModeType.ClipToBoundingBox,
            };
            Add(viewport);

            content = new View { Size = new Size(PanelWidth, ViewportHeight), Position = new Position(0, 0) };
            viewport.Add(content);

            statusLabel = Widgets.Label("", Theme.BodySize, Theme.TextDim, ContentWidth, 60);
            statusLabel.HorizontalAlignment = HorizontalAlignment.Center;
            statusLabel.VerticalAlignment = VerticalAlignment.Center;
            statusLabel.Position = new Position(Pad, 80);
            statusLabel.Hide();
            viewport.Add(statusLabel);

            scrollTrack = Widgets.Rounded(new Color(1f, 1f, 1f, 0.08f), 4, ViewportHeight - 32, 2);
            scrollTrack.Position = new Position(PanelWidth - 10, ViewportTop + 16);
            scrollTrack.Hide();
            Add(scrollTrack);

            scrollThumb = Widgets.Rounded(new Color(1f, 1f, 1f, 0.35f), 4, 60, 2);
            scrollTrack.Add(scrollThumb);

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
            RaiseToTop();
        }

        private void CloseAnimated()
        {
            panelOpen = false;
            openAnim?.Stop();
            closeAnim = Widgets.SlideFadeOut(this, 48, 0, closeAnim, 135, () =>
            {
                if (!panelOpen)
                {
                    Hide();
                }
            });
        }

        public void ShowLoading(string channelName)
        {
            ClearContent();
            if (!string.IsNullOrEmpty(channelName))
            {
                float y = 22;
                AddWrappedBlock(channelName, Theme.BodySize + 4, Theme.Text, bold: true, ref y);
                content.SizeHeight = Math.Max(ViewportHeight, y);
                statusLabel.PositionY = y + 36;
            }
            else
            {
                statusLabel.PositionY = 80;
            }
            statusLabel.Text = T("Loading…");
            statusLabel.Show();
            scrollTrack.Hide();
            ShowAnimated();
        }

        public void ShowError(string channelName, string message)
        {
            ClearContent();
            float y = 22;
            if (!string.IsNullOrEmpty(channelName))
            {
                AddWrappedBlock(channelName, Theme.BodySize + 4, Theme.Text, bold: true, ref y);
                y += 16;
            }
            statusLabel.PositionY = y + 20;
            statusLabel.Text = string.IsNullOrEmpty(message) ? T("Channel info unavailable") : message;
            statusLabel.Show();
            scrollTrack.Hide();
            ShowAnimated();
        }

        public void ShowAbout(ChannelAbout about, string fallbackName)
        {
            ClearContent();
            statusLabel.Hide();

            float y = 24;
            string name = !string.IsNullOrEmpty(about?.Name) ? about.Name : (fallbackName ?? "");
            if (name.Length > 0)
            {
                AddWrappedBlock(name, Theme.BodySize + 4, Theme.Text, bold: true, ref y);
                y += 18;
            }

            // Stats block: Created / Joined date and Total views.
            string joined = about?.JoinedDate?.Trim() ?? "";
            string views = about?.ViewCount?.Trim() ?? "";
            var statsRows = new List<(string Label, string Value)>(2);
            if (joined.Length > 0)
            {
                statsRows.Add((T("Created"), joined));
            }
            if (views.Length > 0)
            {
                statsRows.Add((T("Total views"), views));
            }
            if (statsRows.Count > 0)
            {
                int rowH = 62;
                int cardPad = 14;
                int cardH = cardPad * 2 + statsRows.Count * rowH;
                var card = Widgets.Rounded(new Color(1f, 1f, 1f, 0.06f), ContentWidth, cardH, 14);
                card.Position = new Position(Pad, y);
                int ry = cardPad;
                for (int i = 0; i < statsRows.Count; i++)
                {
                    if (i > 0)
                    {
                        var sep = new View
                        {
                            BackgroundColor = Theme.PanelLine,
                            Size = new Size(ContentWidth - 32, 1),
                            Position = new Position(16, ry - 4),
                        };
                        card.Add(sep);
                    }
                    var k = Widgets.Label(statsRows[i].Label, Theme.SmallSize - 3, Theme.TextDim, ContentWidth - 32, 22);
                    k.Position = new Position(16, ry);
                    card.Add(k);
                    var v = Widgets.Bold(Widgets.Label(statsRows[i].Value, BodyFont, Theme.Text, ContentWidth - 32, 30));
                    v.Position = new Position(16, ry + 24);
                    card.Add(v);
                    ry += rowH;
                }
                AddDynamic(card);
                y += cardH + 24;
            }

            // Description section.
            var descHeading = Widgets.Bold(Widgets.Label(T("Description"), Theme.SmallSize, Theme.TextDim, ContentWidth, 28));
            descHeading.Position = new Position(Pad, y);
            AddDynamic(descHeading);
            y += 34;

            string desc = about?.Description?.Trim() ?? "";
            if (desc.Length > 0)
            {
                AddWrappedBlock(desc, BodyFont, Theme.Text, bold: false, ref y);
            }
            else
            {
                var empty = Widgets.Label(T("No description"), BodyFont, Theme.TextDim, ContentWidth, 32);
                empty.Position = new Position(Pad, y);
                AddDynamic(empty);
                y += 36;
            }

            totalHeight = y + 36;
            content.SizeHeight = Math.Max(ViewportHeight, totalHeight);
            scrollY = 0;
            content.PositionY = 0;
            UpdateScrollbar();
            ShowAnimated();
        }

        public bool HandleKey(string key)
        {
            switch (key)
            {
                case "Up":
                    ScrollBy(-ScrollStep);
                    return true;
                case "Down":
                    ScrollBy(ScrollStep);
                    return true;
                case "Left":
                case "XF86Back":
                case "Escape":
                    CloseAnimated();
                    return false;
            }
            return true;
        }

        private void ScrollBy(float delta)
        {
            float maxScroll = Math.Max(0f, totalHeight - ViewportHeight);
            if (maxScroll <= 0f)
            {
                return;
            }
            float next = Math.Max(0f, Math.Min(maxScroll, scrollY + delta));
            if (Math.Abs(next - scrollY) < 0.5f)
            {
                return;
            }
            scrollY = next;
            scrollAnim = Widgets.Slide(content, 0, -scrollY, scrollAnim, 140);
            UpdateScrollbar();
        }

        private void UpdateScrollbar()
        {
            float maxScroll = totalHeight - ViewportHeight;
            if (maxScroll <= 1f)
            {
                scrollTrack.Hide();
                return;
            }
            float trackH = scrollTrack.SizeHeight;
            float thumbH = Math.Max(48f, trackH * (ViewportHeight / totalHeight));
            float ratio = scrollY / maxScroll;
            scrollThumb.SizeHeight = thumbH;
            scrollThumb.PositionY = ratio * (trackH - thumbH);
            scrollTrack.Show();
        }

        private void AddWrappedBlock(string text, float fontSize, Color color, bool bold, ref float y)
        {
            int chars = Widgets.CharsPerLine(ContentWidth, fontSize);
            List<string> lines = Widgets.WrapLines(text, chars);
            float lineH = fontSize * LineFactor;
            float height = Math.Max(lineH, lines.Count * lineH + 6);
            var label = Widgets.Label(string.Join("\n", lines), fontSize, color, ContentWidth, (int)Math.Ceiling(height));
            label.MultiLine = true;
            label.Ellipsis = false;
            label.Position = new Position(Pad, y);
            if (bold)
            {
                Widgets.Bold(label);
            }
            AddDynamic(label);
            y += height;
        }

        private void AddDynamic(View v)
        {
            content.Add(v);
            dynamicViews.Add(v);
        }

        private void ClearContent()
        {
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
            foreach (View v in dynamicViews)
            {
                content.Remove(v);
                v.Dispose();
            }
            dynamicViews.Clear();
            scrollY = 0;
            totalHeight = 0;
            content.PositionY = 0;
        }

        protected override void Dispose(DisposeTypes type)
        {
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
            if (type == DisposeTypes.Explicit)
            {
                ClearContent();
            }
            base.Dispose(type);
        }
    }
}
