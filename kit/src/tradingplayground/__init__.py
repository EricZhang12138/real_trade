"""Trading Playground — strategy kit.

Write a strategy, run it locally against the house bots, iterate. See GUIDE.md.
"""
from ._core import Side, OrderType, MatchConfig, default_config
from .strategy import Strategy
from .runner import run_match, Result
from . import data

__all__ = [
    "Strategy",
    "Side",
    "OrderType",
    "run_match",
    "Result",
    "MatchConfig",
    "default_config",
    "data",
]

__version__ = "0.1.0"
