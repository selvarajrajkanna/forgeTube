using System;
using System.Collections.Generic;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;

namespace ForgeTube.Ui
{
    // Player option list (subtitles, audio, speed, quality): a title, one line per choice with a check mark on
    // the current one, the focused line lit. Long lists scroll with the focus.
    public class ListPanel : View
    {
        public class Item
        {
            public string Text, Detail, SubText, Badge;
            public string AvatarUrl;   // non-null: show a circular channel icon instead of a checkmark
            public bool Checked;
        }

        private class RowViews
        {
            public View Root, Badge;
            public ImageView Check, Avatar;
            public TextLabel Text, Detail, SubText, BadgeText;
        }

        private const int LineH = 52, Top = 64, MaxVisible = 8, Pad = 14;

        private readonly TextLabel title;
        private readonly View clip, lines, rowSlider;
        private readonly List<RowViews> rows = new List<RowViews>();
        private List<Item> items = new List<Item>();
        private Animation scroll, openAnim, sliderAnim, closeAnim;
        private bool open;

        public int Index { get; private set; }

        public ListPanel()
        {
            BackgroundColor = new Color(0.11f, 0.11f, 0.13f, 0.94f);
            Widgets.Round(this, Theme.PanelRadius);
            title = Widgets.Label("", Theme.BodySize, Theme.Text, 600, 44);
            title.VerticalAlignment = VerticalAlignment.Center;
            title.Position = new Position(24, 12);
            Add(title);
            clip = new View { Position = new Position(0, Top), ClippingMode = ClippingModeType.ClipToBoundingBox };
            Add(clip);
            lines = new View();
            clip.Add(lines);
            rowSlider = Widgets.Rounded(Theme.CardInfoFocused, 100, LineH - 4, 14);
            rowSlider.Position = new Position(Pad, 0);
            lines.Add(rowSlider);
            Hide();
        }

        // Shows the list with its bottom-right corner at (anchorX, bottom), or bottom-left when alignLeft is true.
        public void Open(string heading, List<Item> list, int anchorX, int bottom, int width = 460, bool alignLeft = false)
        {
            closeAnim?.Stop();
            open = true;
            foreach (RowViews r in rows)
            {
                lines.Remove(r.Root);
                r.Root.Dispose();
            }
            rows.Clear();
            items = list;
            title.Text = heading;
            title.SizeWidth = width - 48;
            Index = Math.Max(0, list.FindIndex(i => i.Checked));
            int rowW = width - 2 * Pad;
            int rowH = LineH - 4;
            rowSlider.Size = new Size(rowW, rowH);
            Widgets.SetVisible(rowSlider, list.Count > 0);
            for (int i = 0; i < list.Count; i++)
            {
                Item item = list[i];
                var row = Widgets.Rounded(Color.Transparent, rowW, rowH, 12);
                row.Position = new Position(Pad, i * LineH);
                bool hasAvatar = item.AvatarUrl != null;
                ImageView check = null;
                ImageView avatar = null;
                int textX = 50;
                if (hasAvatar)
                {
                    avatar = Widgets.Round(
                        new ImageView
                        {
                            Size = new Size(34, 34),
                            Position = new Position(12, (rowH - 34) / 2),
                            BackgroundColor = Theme.SurfaceHigh,
                        },
                        17);
                    if (item.AvatarUrl.Length > 0)
                    {
                        Widgets.RoundedImage(avatar, item.AvatarUrl, 17, 34, 34);
                    }
                    row.Add(avatar);
                    textX = 58;
                }
                else
                {
                    check = Widgets.Icon("check", 26);
                    check.Position = new Position(14, (rowH - 26) / 2);
                    Widgets.SetVisible(check, item.Checked);
                    row.Add(check);
                }

                bool detail = !string.IsNullOrEmpty(item.Detail);
                bool hasBadge = !string.IsNullOrEmpty(item.Badge);
                bool hasSub = !string.IsNullOrEmpty(item.SubText);
                int badgeW = hasBadge ? 72 : 0;
                int rightUsed = hasBadge ? badgeW + 20 : 12;
                int subW = hasSub ? (hasAvatar ? 190 : 175) : 0;

                var text = Widgets.Label(item.Text, Theme.BodySize - 2, Theme.Text, rowW - textX - 6 - rightUsed - (hasSub ? subW + 8 : 0), detail ? 28 : rowH);
                text.VerticalAlignment = detail ? VerticalAlignment.Bottom : VerticalAlignment.Center;
                text.Position = new Position(textX, detail ? 2 : 0);
                row.Add(text);

                TextLabel detailLabel = null;
                if (detail)
                {
                    detailLabel = Widgets.Label(item.Detail, Theme.SmallSize - 2, Theme.TextDim, rowW - textX - 6 - rightUsed, 20);
                    detailLabel.Position = new Position(textX, 28);
                    row.Add(detailLabel);
                }

                TextLabel subLabel = null;
                if (hasSub)
                {
                    subLabel = Widgets.Label(item.SubText, Theme.SmallSize - 3, Theme.TextDim, subW, rowH);
                    subLabel.HorizontalAlignment = HorizontalAlignment.End;
                    subLabel.VerticalAlignment = VerticalAlignment.Center;
                    subLabel.Position = new Position(rowW - rightUsed - subW, 0);
                    row.Add(subLabel);
                }

                View badgeView = null;
                TextLabel badgeLabel = null;
                if (hasBadge)
                {
                    badgeView = Widgets.Rounded(new Color(1f, 1f, 1f, 0.14f), badgeW, 24, 12);
                    badgeView.Position = new Position(rowW - badgeW - 12, (rowH - 24) / 2);
                    badgeLabel = Widgets.Label(item.Badge, Theme.SmallSize - 4, Theme.Text, badgeW, 24);
                    badgeLabel.HorizontalAlignment = HorizontalAlignment.Center;
                    badgeLabel.VerticalAlignment = VerticalAlignment.Center;
                    badgeView.Add(badgeLabel);
                    row.Add(badgeView);
                }

                lines.Add(row);
                rows.Add(new RowViews
                {
                    Root = row, Check = check, Avatar = avatar, Text = text, Detail = detailLabel,
                    SubText = subLabel, Badge = badgeView, BadgeText = badgeLabel,
                });
            }
            int visible = Math.Min(MaxVisible, list.Count);
            Size = new Size(width, Top + visible * LineH + 12);
            clip.Size = new Size(width, visible * LineH);
            float targetX = alignLeft ? anchorX : anchorX - width;
            float targetY = bottom - SizeHeight;
            lines.PositionY = 0;
            openAnim = Widgets.SlideFadeIn(this, targetX, targetY, 0, 18, openAnim, 160);
            Refresh(false);
        }

        public void CloseAnimated()
        {
            if (!open)
            {
                Hide();
                return;
            }
            open = false;
            openAnim?.Stop();
            closeAnim = Widgets.SlideFadeOut(this, 0, 16, closeAnim, 135, () =>
            {
                if (!open)
                {
                    Hide();
                }
            });
        }

        public void Move(int delta)
        {
            Index = Math.Max(0, Math.Min(items.Count - 1, Index + delta));
            Refresh(true);
        }

        private void Refresh(bool animate)
        {
            for (int i = 0; i < rows.Count; i++)
            {
                bool f = i == Index;
                RowViews r = rows[i];
                if (r.Check != null)
                {
                    r.Check.Color = f ? new Color(0.16f, 0.16f, 0.16f, 1f) : Color.White;
                }
                r.Text.TextColor = f ? Theme.CardTextFocused : Theme.Text;
                if (f) Widgets.Bold(r.Text); else Widgets.Regular(r.Text);
                if (r.Detail != null)
                {
                    r.Detail.TextColor = f ? new Color(0.33f, 0.33f, 0.33f, 1f) : Theme.TextDim;
                }
                if (r.SubText != null)
                {
                    r.SubText.TextColor = f ? new Color(0.33f, 0.33f, 0.33f, 1f) : Theme.TextDim;
                }
                if (r.Badge != null)
                {
                    r.Badge.BackgroundColor = f ? new Color(0f, 0f, 0f, 0.14f) : new Color(1f, 1f, 1f, 0.14f);
                    r.BadgeText.TextColor = f ? Theme.CardTextFocused : Theme.Text;
                }
            }
            if (rows.Count > 0)
            {
                float pillY = Index * LineH;
                if (animate)
                {
                    sliderAnim = Widgets.SlideY(rowSlider, pillY, sliderAnim, 155, Widgets.ExpressiveSpring);
                }
                else
                {
                    sliderAnim?.Stop();
                    rowSlider.PositionY = pillY;
                }
            }
            // Keep the focused line inside the window, one line of context when possible.
            int first = Math.Max(0, Math.Min(Index - MaxVisible + 2, items.Count - MaxVisible));
            float y = -first * LineH;
            if (animate)
            {
                scroll = Widgets.Slide(lines, 0, y, scroll, 140);
            }
            else
            {
                lines.PositionY = y;
            }
        }

        protected override void Dispose(DisposeTypes type)
        {
            if (scroll != null)
            {
                scroll.Stop();
                scroll.Dispose();
                scroll = null;
            }
            if (openAnim != null)
            {
                openAnim.Stop();
                openAnim.Dispose();
                openAnim = null;
            }
            if (sliderAnim != null)
            {
                sliderAnim.Stop();
                sliderAnim.Dispose();
                sliderAnim = null;
            }
            if (closeAnim != null)
            {
                closeAnim.Stop();
                closeAnim.Dispose();
                closeAnim = null;
            }
            if (type == DisposeTypes.Explicit)
            {
                foreach (RowViews r in rows)
                {
                    lines.Remove(r.Root);
                    r.Root.Dispose();
                }
                rows.Clear();
            }
            base.Dispose(type);
        }
    }
}
