"""Bind local world projection to the current stock connection and save."""


def projection_binding(client, visit):
    if visit is not None and client.stock_interaction_scope() == visit:
        return visit, client.last_game.get("save_scope"), getattr(client, "stock_join_generation", 0)


class ProjectionRetry:
    delay = .15

    def __init__(self, limit):
        self.limit = limit
        self.scope = None
        self.pending = {}

    def bind(self, scope):
        if scope != self.scope:
            self.scope = scope
            self.pending.clear()

    def waiting(self, actor, state, now):
        previous = self.pending.get(actor)
        return previous is not None and now < previous[1] and state == previous[0]

    def record(self, actor, state, unavailable, deadline):
        self.pending.pop(actor, None)
        if unavailable:
            if len(self.pending) == self.limit:
                del self.pending[next(iter(self.pending))]
            self.pending[actor] = state, deadline
