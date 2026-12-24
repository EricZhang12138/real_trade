"""Trading Playground — strategy kit.

Write a strategy, run it locally against the house bots, iterate. See GUIDE.md.
"""
from ._core import Side, OrderType, MatchConfig, L1Config, default_config
from .strategy import Strategy
from .runner import run_match, run_l1_match, Result
from .metering import OpcodeMeter
from . import data
from . import policy

__all__ = [
    "Strategy",
    "Side",
    "OrderType",
    "run_match",
    "run_l1_match",
    "Result",
    "MatchConfig",
    "L1Config",
    "default_config",
    "OpcodeMeter",
    "data",
    "policy",
]

__version__ = "0.1.0"
