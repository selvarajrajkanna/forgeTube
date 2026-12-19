using Tizen.NUI;
using Tizen.NUI.BaseComponents;

namespace ForgeTube.Ui
{
    /// <summary>
    /// Sprite-sheet helper for unscaled PixelArea storyboard compositing.
    /// </summary>
    internal static class UiShaders
    {
        /// <summary>
        /// Loads a sprite sheet unscaled (DesiredWidth/DesiredHeight = true sheet pixel dimensions)
        /// so RelativeVector4 PixelArea crops stay aligned without ClipToBoundingBox or oversized views.
        /// </summary>
        public static void LoadSpriteSheet(ImageView iv, string url, int sheetWidth, int sheetHeight)
        {
            using (var map = new PropertyMap())
            using (var typeVal = new PropertyValue((int)Visual.Type.Image))
            using (var urlVal = new PropertyValue(url ?? ""))
            using (var wVal = new PropertyValue(sheetWidth))
            using (var hVal = new PropertyValue(sheetHeight))
            {
                map.Add((int)Visual.Property.Type, typeVal);
                map.Add((int)ImageVisualProperty.URL, urlVal);
                map.Add((int)ImageVisualProperty.DesiredWidth, wVal);
                map.Add((int)ImageVisualProperty.DesiredHeight, hVal);
                iv.Image = map;
            }
        }
    }
}
