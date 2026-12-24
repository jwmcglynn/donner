"""The value of an environment option after every rc file and config has added to it."""

def effective_environment(values):
    """Resolves the entries of `--action_env` or `--host_action_env`.

    A transition reads one entry for each time the option was given, including entries that a later
    one replaced or unset, and Bazel hashes the list a transition returns into the output directory
    name. A variable also keeps the position where it was first given. Returning only the entries
    that count, in one order, gives hosts whose rc files differ in replaced entries the same output
    paths, and so the same action keys.

    Args:
      values: `NAME=VALUE`, `NAME` (inherit) and `=NAME` (unset) entries, in option order.

    Returns:
      The last entry of each variable that is still set, sorted.
    """
    seen = {}
    effective = []
    for value in reversed(values):
        unset = value.startswith("=")
        name = value[1:] if unset else value.split("=", 1)[0]
        if name in seen:
            continue
        seen[name] = True
        if not unset:
            effective.append(value)
    return sorted(effective)
