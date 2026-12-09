"""Python access to agent skills through a caller-owned RPC dispatch function.

The caller owns authentication, session lifetime, transport, permissions, and
any concurrency control. These helpers make no network or filesystem access
of their own and return the dispatch result unchanged.
"""


def _validate(dispatch, session_id):
    """Reject malformed local inputs before invoking the supplied transport."""
    if not callable(dispatch):
        raise TypeError('dispatch must be callable')
    if not isinstance(session_id, str) or not session_id:
        raise ValueError('session_id must be a nonempty string')


def list_skills(dispatch, session_id):
    """Return the authenticated session's skill catalog from the host dispatch.

    The transport determines errors and execution context; its result and any
    exception are propagated without caching or modifying external state here.
    """
    _validate(dispatch, session_id)
    return dispatch('agent.skills.list', {'session_id': session_id})


def find_iso(dispatch, session_id, request):
    """Invoke the built-in ISO skill with a caller-provided textual request.

    The host remains responsible for models, web tools and authorization.
    The returned value and failures are exactly those of the injected dispatch.
    """
    _validate(dispatch, session_id)
    if not isinstance(request, str):
        raise TypeError('request must be a string')
    return dispatch('agent.run', {'session_id': session_id, 'skill': 'find-iso',
                                  'skill_arguments': request})
