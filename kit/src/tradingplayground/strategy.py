"""The strategy interface players implement."""
import operator

from ._core import Action, NewOrder, Side, OrderType


def _ticks(name, v):
    """Prices and qtys are integer ticks (determinism contract) — a float order
    would silently truncate and desync a replay. Accept anything implementing the
    integer protocol (int, numpy ints) via operator.index; reject floats/other
    with a clear error, as strategy-kit-design.md §3 promises."""
    try:
        return operator.index(v)
    except TypeError:
        raise TypeError(
            f"{name} must be an integer number of ticks, not {type(v).__name__} ({v!r})"
        ) from None


class Strategy:
    """Subclass this and implement ``on_step``.

    Inside ``on_step(obs)`` queue orders with the helpers below; they are applied
    (cancels first, then orders) when the step's book is matched.

      self.limit(side, px, qty)   # rest/cross a limit order (px in integer ticks)
      self.market(side, qty)      # immediate-or-cancel market order
      self.cancel(order_id)       # cancel one of your resting orders

    Use ``self.rng`` for any randomness so your strategy stays reproducible.
    ``self.position``, ``self.cash`` and ``self.config`` are also available.

    Nobody tells you what the asset is worth. You have the order book
    (``obs.bids``, ``obs.asks``) and the trades (``obs.recent_trades``), and
    that is all; see GUIDE.md section 4. How much of the book you are shown is
    the match's data level (``self.config.data_level``, GUIDE.md section 2).
    """

    # ---- override these -------------------------------------------------
    def on_start(self, config):
        pass

    def on_step(self, obs):
        raise NotImplementedError("implement on_step(self, obs)")

    def on_md(self, obs):
        """Market-data event (Tier L1). You are woken with fresh data and the
        orders you queue arrive at the matcher after your latency. Defaults to
        ``on_step`` so an L0 strategy runs on L1 unchanged."""
        self.on_step(obs)

    # Optional, Tier L1 only: define any of these to be woken between ticks. Events
    # that happen while your code is busy arrive together as one list. ``obs`` is
    # fresh: the book and your position as they are now.
    def on_trade(self, obs, trades):
        """Someone traded (``.px``, ``.qty``, ``.aggressor``) — possibly you."""

    def on_fill(self, obs, fills):
        """Your own orders traded (``.order_id``, ``.side``, ``.px``, ``.qty``)."""

    def on_reject(self, obs, rejects):
        """Your orders were refused (``.reason``: 1 = position limit, 2 = invalid
        price or quantity; plus ``.side``, ``.px``, ``.qty``)."""

    def on_end(self, result):
        pass

    # ---- helpers for use inside on_step ---------------------------------
    def limit(self, side: Side, px: int, qty: int):
        self._orders.append(NewOrder(side, OrderType.LIMIT, _ticks("px", px), _ticks("qty", qty)))

    def market(self, side: Side, qty: int):
        self._orders.append(NewOrder(side, OrderType.MARKET, 0, _ticks("qty", qty)))

    def cancel(self, order_id: int):
        self._cancels.append(_ticks("order_id", order_id))

    # ---- internal: called by the C++ engine adapter --------------------
    def _on_start(self, config, agent_id):
        self.config = config
        self.agent_id = agent_id
        self.on_start(config)

    def _wake_mask(self) -> int:
        """Which wake-ups this strategy defines (tp::WakeKind bits)."""
        return sum(bit for name, bit in (("on_trade", 1), ("on_fill", 2), ("on_reject", 4))
                   if getattr(type(self), name) is not getattr(Strategy, name))

    def _act(self, obs, rng) -> Action:
        return self._call(obs, rng, self.on_md, obs)

    def _wake(self, obs, wake, rng) -> Action:
        return self._call(obs, rng, self._on_wake, obs, wake)

    def _on_wake(self, obs, wake):
        if wake.fills:
            self.on_fill(obs, wake.fills)
        if wake.rejects:
            self.on_reject(obs, wake.rejects)
        if wake.trades:
            self.on_trade(obs, wake.trades)

    def _call(self, obs, rng, fn, *args) -> Action:
        self._orders = []
        self._cancels = []
        self.obs = obs
        self.rng = rng
        self.position = obs.position
        self.cash = obs.cash
        meter = getattr(self, "_meter", None)   # Phase C: set by the runner
        if meter is not None:
            meter.measure(fn, *args)
            self._last_cost_ns = meter.cost_ns
        else:
            self._last_cost_ns = -1   # never leak a stale metered cost
            fn(*args)
        a = Action()
        a.orders = self._orders
        a.cancels = self._cancels
        return a

    def _on_end(self, result):
        self.on_end(result)
