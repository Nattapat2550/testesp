def sanitized_exception(error):
    """Keep stack locations and exception type without copying an exception's attached data."""
    safe_error = RuntimeError(type(error).__name__)
    return RuntimeError, safe_error, error.__traceback__
