// Display helpers. Temperatures are stored and sent in °F everywhere
// (recipes, the learning algorithm, the machine's boilerTemp); the app just
// shows them in °C.

export const fToC = (f: number) => Math.round(((f - 32) * 5) / 9);

// "93°C", or "--" when there's no reading
export const formatTempC = (f: number | null | undefined) =>
  f == null ? "--" : `${fToC(f)}°C`;
