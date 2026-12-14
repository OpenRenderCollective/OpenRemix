// The CIE 1931 2-degree colour matching functions as the multi-lobe piecewise
// Gaussian fit of Wyman, Sloan and Shirley 2013, "Simple Analytic
// Approximations to the CIE XYZ Color Matching Functions" (JCGT 2(2)).
float cmfLobe(float wavelength, float mean, float below, float above) {
  float t = (wavelength - mean) / (wavelength < mean ? below : above);
  return exp(-.5 * t * t);
}
vec3 cmfXyz(float wavelength) {
  return vec3(1.056 * cmfLobe(wavelength, 599.8, 37.9, 31.0) + .362 * cmfLobe(wavelength, 442.0, 16.0, 26.7) -
                  .065 * cmfLobe(wavelength, 501.1, 20.4, 26.2),
              .821 * cmfLobe(wavelength, 568.8, 46.9, 40.5) + .286 * cmfLobe(wavelength, 530.9, 16.3, 31.1),
              1.217 * cmfLobe(wavelength, 437.0, 11.8, 36.0) + .681 * cmfLobe(wavelength, 459.0, 26.0, 13.8));
}
// CIE XYZ to linear BT.709 (D65 white).
vec3 xyzToRec709(vec3 xyz) {
  return mat3(3.2406, -.9689, .0557, -1.5372, 1.8758, -.2040, -.4986, .0415, 1.0570) * xyz;
}
