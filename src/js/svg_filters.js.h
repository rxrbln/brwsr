// The interfaces of filter elements (Filter Effects Module Level 1, chapter 9 and appendix A)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// A chunk of js_engine.cc that is loaded with the first filter primitive or the first use of a name

R"JS(
(function(G, _H) {
  const area = ' x:L=0% y:L=0% width:L=100% height:L=100% result:S', input = area + ' in1@in:S', unit = ' kernelUnitLengthX@kernelUnitLength:1=0 kernelUnitLengthY@kernelUnitLength:2=0';
  const deviation = (v) => ` stdDeviationX@stdDeviation:1=${v} stdDeviationY@stdDeviation:2=${v}`, position = ' x:#=0 y:#=0 z:#=0', channels = ':E=R/G/B/A,4';
  // The name of the element without fe, then the members as in js_engine.cc
  for (const line of ['Blend in2:S mode:E=normal/multiply/screen/darken/lighten/overlay/color-dodge/color-burn/hard-light/soft-light/difference/exclusion/hue/saturation/color/luminosity,1' + input,
    'ColorMatrix type:E=matrix/saturate/hueRotate/luminanceToAlpha,1 values:n=' + input, 'ComponentTransfer' + input,
    'Composite in2:S operator:E=over/in/out/atop/xor/arithmetic,1,lighter k1:#=0 k2:#=0 k3:#=0 k4:#=0' + input,
    'ConvolveMatrix orderX@order:i=3 orderY@order:j=3 kernelMatrix:n= divisor:#=1 bias:#=0 targetX:I=0 targetY:I=0 edgeMode:E=duplicate/wrap/none,1 preserveAlpha:B' + unit + input,
    'DiffuseLighting surfaceScale:#=1 diffuseConstant:#=1' + unit + input, 'DisplacementMap in2:S scale:#=0 xChannelSelector' + channels + ' yChannelSelector' + channels + input,
    'DistantLight azimuth:#=0 elevation:#=0', 'DropShadow dx:#=2 dy:#=2' + deviation(2) + input, 'Flood' + area, 'GaussianBlur' + deviation(0) + input, 'Image href:H preserveAspectRatio:P=xMidYMid' + area,
    'Merge' + area, 'MergeNode in1@in:S', 'Morphology operator:E=erode/dilate,1 radiusX@radius:1=0 radiusY@radius:2=0' + input, 'Offset dx:#=0 dy:#=0' + input, 'PointLight' + position,
    'SpecularLighting surfaceScale:#=1 specularConstant:#=1 specularExponent:#=1' + unit + input, 'SpotLight pointsAtX:#=0 pointsAtY:#=0 pointsAtZ:#=0 specularExponent:#=1 limitingConeAngle:#=0' + position, 'Tile' + input,
    'Turbulence baseFrequencyX@baseFrequency:1=0 baseFrequencyY@baseFrequency:2=0 numOctaves:I=1 seed:#=0 stitchTiles:E=stitch/noStitch,2 type:E=fractalNoise/turbulence,2' + area,
    ' type:E=identity/table/discrete/linear/gamma,1 tableValues:n= slope:#=1 intercept:#=0 amplitude:#=1 exponent:#=1 offset:#=0', 'FuncR', 'FuncG', 'FuncB', 'FuncA']) {
    const at = line.indexOf(' '), tag = at < 0 ? line : line.slice(0, at), name = tag ? `SVGFE${tag}Element` : 'SVGComponentTransferFunctionElement';
    const C = G[name] = class extends (tag.startsWith('Func') ? G.SVGComponentTransferFunctionElement : G.SVGElement) {};
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    if (at >= 0) _H.__brwsr_svg_members(name + line.slice(at));
    if (tag) _H.__brwsr_svg_interface('fe' + tag, C.prototype);
  }
  for (const C of [G.SVGFEDropShadowElement, G.SVGFEGaussianBlurElement]) Object.defineProperty(C.prototype, 'setStdDeviation', {
    value: { setStdDeviation(x, y) { if (arguments.length < 2) throw new TypeError(`2 arguments required, but only ${arguments.length} present.`); _H.__brwsr_svg_pair(this, 'stdDeviation', x, y); } }.setStdDeviation,
    writable: true, enumerable: true, configurable: true
  });
  for (const line of ['SVGFEBlendElement SVG_FEBLEND_MODE_ UNKNOWN NORMAL MULTIPLY SCREEN DARKEN LIGHTEN OVERLAY COLOR_DODGE COLOR_BURN HARD_LIGHT SOFT_LIGHT DIFFERENCE EXCLUSION HUE SATURATION COLOR LUMINOSITY',
    'SVGFEColorMatrixElement SVG_FECOLORMATRIX_TYPE_ UNKNOWN MATRIX SATURATE HUEROTATE LUMINANCETOALPHA', 'SVGComponentTransferFunctionElement SVG_FECOMPONENTTRANSFER_TYPE_ UNKNOWN IDENTITY TABLE DISCRETE LINEAR GAMMA',
    'SVGFECompositeElement SVG_FECOMPOSITE_OPERATOR_ UNKNOWN OVER IN OUT ATOP XOR ARITHMETIC', 'SVGFEConvolveMatrixElement SVG_EDGEMODE_ UNKNOWN DUPLICATE WRAP NONE', 'SVGFEDisplacementMapElement SVG_CHANNEL_ UNKNOWN R G B A',
    'SVGFEMorphologyElement SVG_MORPHOLOGY_OPERATOR_ UNKNOWN ERODE DILATE', 'SVGFETurbulenceElement SVG_TURBULENCE_TYPE_ UNKNOWN FRACTALNOISE TURBULENCE', 'SVGFETurbulenceElement SVG_STITCHTYPE_ UNKNOWN STITCH NOSTITCH']) {
    const [C, prefix, ...names] = line.split(' ');
    for (const to of [G[C], G[C].prototype]) names.forEach((k, value) => Object.defineProperty(to, prefix + k, { value, enumerable: true }));
  }
})(globalThis, this);
)JS"
