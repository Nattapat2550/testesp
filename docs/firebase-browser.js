export const store = {
  get(key) {
    try { return localStorage.getItem(key) || ""; } catch { return ""; }
  },
  set(key, value) {
    try { localStorage.setItem(key, value); } catch { /* Storage is optional. */ }
  },
  del(key) {
    try { localStorage.removeItem(key); } catch { /* Storage is optional. */ }
  },
};

export async function loadFirebaseConfig() {
  try {
    const response = await fetch(new URL("./firebase-config.json", import.meta.url));
    if (!response.ok) return null;
    const { apiKey, databaseUrl } = await response.json();
    if (typeof apiKey !== "string" || !apiKey.trim()) return null;
    const url = new URL(databaseUrl);
    if (url.protocol !== "https:" || url.username || url.password ||
        url.search || url.hash || !/^\/*$/.test(url.pathname)) return null;
    return { apiKey: apiKey.trim(), base: url.origin };
  } catch {
    return null;
  }
}

function firebaseError(response, body, fatal = false) {
  return Object.assign(new Error(body?.error?.message || "HTTP " + response.status), { fatal });
}

export function createFirebaseClient(config) {
  let idToken = "";
  let expires = 0;
  let refreshing;
  let session = 0;

  function acceptToken(id, lifetime, refreshToken, generation) {
    if (generation !== session) throw new Error("Session changed");
    if (typeof id !== "string" || !id) throw new Error("Invalid Firebase token");
    idToken = id;
    const seconds = Number(lifetime) || 3600;
    expires = Date.now() + (seconds > 300 ? seconds - 300 : seconds) * 1000;
    if (typeof refreshToken === "string" && refreshToken) store.set("rt", refreshToken);
  }

  async function signIn(email, password) {
    const generation = ++session;
    refreshing = undefined;
    idToken = "";
    const url = "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=" +
      encodeURIComponent(config.apiKey);
    const response = await fetch(url, {
      method: "POST", redirect: "error", headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ email, password, returnSecureToken: true }),
    });
    const data = await response.json();
    if (!response.ok) throw firebaseError(response, data);
    acceptToken(data.idToken, data.expiresIn, data.refreshToken, generation);
  }

  async function exchangeRefreshToken(generation) {
    const saved = store.get("rt");
    if (!saved) throw Object.assign(new Error("ยังไม่ได้ล็อกอิน"), { fatal: true });
    const url = "https://securetoken.googleapis.com/v1/token?key=" + encodeURIComponent(config.apiKey);
    const response = await fetch(url, {
      method: "POST", redirect: "error",
      headers: { "Content-Type": "application/x-www-form-urlencoded" },
      body: new URLSearchParams({ grant_type: "refresh_token", refresh_token: saved }),
    });
    const data = await response.json();
    if (!response.ok) throw firebaseError(response, data, [400, 401, 403].includes(response.status));
    acceptToken(data.id_token, data.expires_in, data.refresh_token, generation);
  }

  async function refreshToken() {
    if (!refreshing) refreshing = exchangeRefreshToken(session);
    const pending = refreshing;
    try {
      await pending;
    } finally {
      if (refreshing === pending) refreshing = undefined;
    }
  }

  async function send(method, path, body, extra) {
    if (!idToken || Date.now() >= expires) await refreshToken();
    const token = idToken;
    const query = new URLSearchParams(extra);
    query.set("auth", token);
    const response = await fetch(config.base + path + ".json?" + query, {
      method, redirect: "error",
      ...(body === undefined ? {} : { headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) }),
    });
    return { response, token };
  }

  async function request(method, path, body, extra) {
    let { response, token } = await send(method, path, body, extra);
    if (response.status === 401) {
      if (token === idToken) idToken = "";
      ({ response } = await send(method, path, body, extra));
    }
    if (!response.ok) throw firebaseError(response);
    return response.json();
  }

  function signOut() {
    session++;
    idToken = "";
    refreshing = undefined;
    store.del("rt");
  }

  return { signIn, refreshToken, request, signOut };
}
