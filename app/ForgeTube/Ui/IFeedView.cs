using System;
using ForgeTube.Data;

namespace ForgeTube.Ui
{
    // What the home screen needs from a feed shown beside the rail (rows by topic or a grid).
    public interface IFeedView
    {
        int Count { get; }
        bool ShowingPlaceholders { get; }
        VideoItem FocusedItem { get; }
        string PositionText { get; }
        event Action InitialLoadFinished;
        void SetFocused(bool value);
        bool Move(string key);
        bool ScrollToTop();
        void RefreshProgress();
        void Refresh();
        void Wake();       // shown again: resume filling its cards
        void UnloadAll();  // hidden: release card GPU textures / labels while keeping fetched data
    }
}
