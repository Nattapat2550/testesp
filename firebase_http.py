"""Verified HTTPS transport shared by the Firebase vision and webcam clients."""

from urllib.parse import urlencode, urlsplit
from urllib.request import HTTPRedirectHandler, build_opener


SIGN_IN_URL = "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword"


class _RejectRedirects(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


_opener = build_opener(_RejectRedirects())


def _https_url(url):
    error = "Expected an HTTPS URL without embedded credentials."
    try:
        parts = urlsplit(url)
        valid = (
            parts.scheme == "https"
            and bool(parts.hostname)
            and (parts.port is None or parts.port > 0)
            and parts.username is None
            and parts.password is None
            and not any(char.isspace() or ord(char) < 32 or char in "#\\" for char in url)
        )
    except ValueError:
        raise ValueError(error) from None
    if not valid:
        raise ValueError(error)
    return parts


def require_config(db_url, token, api_key, email, password):
    error = "FIREBASE_DB_URL must be an HTTPS database root URL."
    try:
        parts = _https_url(db_url)
    except ValueError:
        raise ValueError(error) from None
    if parts.path not in ("", "/") or "?" in db_url:
        raise ValueError(error)
    if not (token or (api_key and email and password)):
        raise ValueError("Set FIREBASE_AUTH_TOKEN or the Firebase API key, email and password.")


def database_url(db_url, path, token):
    require_config(db_url, token, "", "", "")
    query = urlencode({"auth": token})
    return f"{db_url.rstrip('/')}/{path.strip('/')}.json?{query}"


def open_https(request, *, timeout):
    _https_url(request.full_url)
    return _opener.open(request, timeout=timeout)
