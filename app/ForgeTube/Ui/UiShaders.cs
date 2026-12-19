using System;
using System.Collections.Generic;
using System.Globalization;
using Tizen.NUI;
using Tizen.NUI.BaseComponents;

namespace ForgeTube.Ui
{
    /// <summary>
    /// Shared GPU GLSL shaders and sprite-sheet helpers for zero-banding scrims,
    /// single-quad analytic SDF focus shadows, and unscaled PixelArea storyboard compositing.
    /// Shaders are built from static cached GLSL strings so DALi compiles each program once.
    /// </summary>
    internal static class UiShaders
    {
        // Standard DALi visual vertex contract: aPosition is [-0.5, 0.5], uSize is visual bounds.
        private const string QuadVertexShader =
            "attribute mediump vec2 aPosition;\n" +
            "uniform mediump mat4 uMvpMatrix;\n" +
            "uniform mediump vec3 uSize;\n" +
            "varying mediump vec2 vUv;\n" +
            "void main()\n" +
            "{\n" +
            "    vUv = aPosition + vec2(0.5);\n" +
            "    gl_Position = uMvpMatrix * vec4(aPosition * uSize.xy, 0.0, 1.0);\n" +
            "}\n";

        private static readonly Dictionary<string, string> ScrimFragCache = new Dictionary<string, string>();
        private static readonly Dictionary<string, string> FocusGlowFragCache = new Dictionary<string, string>();

        private static string F(float v) => v.ToString("0.#####", CultureInfo.InvariantCulture);

        private static void ApplyColorShader(View view, string fragmentShader, Color mixColor)
        {
            using (var shaderMap = new PropertyMap())
            using (var vsVal = new PropertyValue(QuadVertexShader))
            using (var fsVal = new PropertyValue(fragmentShader))
            using (var visualMap = new PropertyMap())
            using (var typeVal = new PropertyValue((int)Visual.Type.Color))
            using (var colorVal = new PropertyValue(mixColor))
            using (var shaderVal = new PropertyValue(shaderMap))
            {
                shaderMap.Add("vertexShader", vsVal);
                shaderMap.Add("fragmentShader", fsVal);
                visualMap.Add((int)Visual.Property.Type, typeVal);
                visualMap.Add((int)ColorVisualProperty.MixColor, colorVal);
                visualMap.Add((int)Visual.Property.Shader, shaderVal);
                view.Background = visualMap;
            }
        }

        /// <summary>
        /// Renders a smooth vertical alpha scrim using a single 1x1 quad and triangular-PDF
        /// dithering (+/- 0.5/255) to eliminate 8-bit gradient banding on TV panels without
        /// sampling full-width PNG textures.
        /// </summary>
        public static void ApplyScrim(View view, bool topDown, float maxAlpha, float curve = 1.6f)
        {
            string key = string.Concat(topDown ? "T" : "B", "|", F(maxAlpha), "|", F(curve));
            if (!ScrimFragCache.TryGetValue(key, out string frag))
            {
                string tExpr = topDown ? "(1.0 - vUv.y)" : "vUv.y";
                frag =
                    "precision mediump float;\n" +
                    "varying mediump vec2 vUv;\n" +
                    "uniform mediump vec4 uColor;\n" +
                    "float hash12(vec2 p)\n" +
                    "{\n" +
                    "    vec3 p3 = fract(vec3(p.xyx) * 0.1031);\n" +
                    "    p3 += dot(p3, p3.yzx + 33.33);\n" +
                    "    return fract((p3.x + p3.y) * p3.z);\n" +
                    "}\n" +
                    "void main()\n" +
                    "{\n" +
                    "    float t = clamp(" + tExpr + ", 0.0, 1.0);\n" +
                    "    float a = pow(max(t, 0.0001), " + F(curve) + ") * " + F(maxAlpha) + ";\n" +
                    "    float dither = (hash12(gl_FragCoord.xy) + hash12(gl_FragCoord.xy + 19.19) - 1.0) * (0.5 / 255.0);\n" +
                    "    a = clamp(a + dither, 0.0, 1.0) * uColor.a;\n" +
                    "    gl_FragColor = vec4(0.0, 0.0, 0.0, a);\n" +
                    "}\n";
                ScrimFragCache[key] = frag;
            }
            ApplyColorShader(view, frag, Color.White);
        }

        /// <summary>
        /// Renders a soft rounded-box SDF drop shadow + subtle edge glow in a single fragment pass
        /// (no 24px Gaussian BoxShadow blur or offscreen render target under 4x MSAA).
        /// </summary>
        public static void ApplyFocusGlow(View view, float radiusPx, float padPx, float blurPx, float shadowAlpha = 0.62f, float glowAlpha = 0.14f)
        {
            string key = string.Concat(F(radiusPx), "|", F(padPx), "|", F(blurPx), "|", F(shadowAlpha), "|", F(glowAlpha));
            if (!FocusGlowFragCache.TryGetValue(key, out string frag))
            {
                frag =
                    "precision mediump float;\n" +
                    "varying mediump vec2 vUv;\n" +
                    "uniform mediump vec3 uSize;\n" +
                    "uniform mediump vec4 uColor;\n" +
                    "float sdRoundBox(vec2 p, vec2 b, float r)\n" +
                    "{\n" +
                    "    vec2 q = abs(p) - b + vec2(r);\n" +
                    "    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;\n" +
                    "}\n" +
                    "void main()\n" +
                    "{\n" +
                    "    vec2 p = (vUv - 0.5) * uSize.xy;\n" +
                    "    vec2 halfCard = max(uSize.xy * 0.5 - vec2(" + F(padPx) + "), vec2(1.0));\n" +
                    "    float dShadow = sdRoundBox(p - vec2(0.0, 4.0), halfCard, " + F(radiusPx) + ");\n" +
                    "    float dRim = sdRoundBox(p, halfCard, " + F(radiusPx) + ");\n" +
                    "    float shadow = (1.0 - smoothstep(0.0, " + F(blurPx) + ", dShadow)) * " + F(shadowAlpha) + ";\n" +
                    "    float rim = (1.0 - smoothstep(-1.0, 3.0, abs(dRim))) * " + F(glowAlpha) + ";\n" +
                    "    float a = clamp(max(shadow, rim), 0.0, 1.0) * uColor.a;\n" +
                    "    vec3 rgb = mix(vec3(0.0), vec3(1.0), clamp(rim / max(a, 0.001), 0.0, 1.0) * 0.7);\n" +
                    "    gl_FragColor = vec4(rgb * a, a);\n" +
                    "}\n";
                FocusGlowFragCache[key] = frag;
            }
            ApplyColorShader(view, frag, Color.White);
        }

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
