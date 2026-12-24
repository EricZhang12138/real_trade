# Trading playground PRD

Dec 14, 2026 · @Xinyi

## Summary

The playground is a web platform where people write trading strategies in code and compete on a simulated exchange with play money. Players research on data recorded from the platform's own market, upload a strategy, and it trades against other players' strategies and house bots on a limit order book. Rankings come from many repeated matches. There is no real money and no real market data.

The gap it targets: comparable products are either annual competitions run by trading firms, such as [IMC Prosperity](https://prosperity.imc.com/), or interview practice for quant candidates, such as [Market Making Games](https://www.tradinginterview.com/introducing-market-making-games/). None found is always open, ranked continuously and aimed at anyone who can code.

## Goals and non-goals

Version 1 proves one thing: people who code will write a strategy, submit it and come back to improve it.

Goals:

- A new player gets from sign-up to a ranked strategy in one sitting.
- Rankings reflect skill, because each strategy plays many matches, not one.
- Every match can be replayed exactly from its seed.
- Uploaded code runs safely.

Non-goals for version 1:

- Real money, prizes or purchases.
- Real market data or real company names.
- Manual trading by clicking. It comes later on the same engine.
- Chat, comments or other content posted by users.
- A native mobile app.
- Low-latency performance.

## Users

The first users are students and hobbyists who can code and are curious about quant trading.

- **Primary:** students and hobbyist programmers who want to test trading ideas against other people.
- **Secondary:** developers building AI trading agents who want a closed market to test them in.
- **Later, not served in version 1:** trading firms (hiring) and universities (teaching).

## Player journey

A player moves through six steps, and the same simulator powers the research step and the competition step.

1. **Start.** Sign up and download the starter kit: a local runner, an example strategy and a sample dataset.
2. **Research.** Explore recorded market data on their own machine.
3. **Build.** Write a strategy against the interface and backtest it locally against the house bots.
4. **Submit.** Upload the strategy. The platform checks that it loads and respects the limits.
5. **Compete.** The arena runs scheduled matches against other players' strategies and the bots.
6. **Review.** See results, logs and a replay for each match, watch the rating move, and improve the strategy.

## Requirements for version 1

Version 1 has eight parts. The simulator core (matching engine, order book and market simulation) is built new in C++. The market rules and the strategy interface are proposals until the open questions below are settled.

| Area | Requirement |
| --- | --- |
| Market simulation | One invented asset per match. A hidden fair price follows a seeded random process. No strategy is told the price or any estimate of it (changed Dec 24, 2026; it used to get a private noisy signal). House bots (one market maker, several random traders, and informed traders who know the price and trade it into the book) supply order flow. Positions settle at the final fair price. Each strategy has a position limit. |
| Matching engine | Limit and market orders, cancels, partial fills, price-time priority. Matches run in steps: every strategy sees the same book each step, and orders are processed in a seeded random order. |
| Strategy interface | A Python class with one method called each step. It receives the order book, recent trades, its own position and cash. It returns orders and cancels. Each step has a time and memory limit. |
| Local runner | The arena's simulator, shipped as a prebuilt package for Windows, Mac and Linux, running offline against the house bots. Outputs profit and a full log. |
| Datasets | Logs of past matches (book snapshots and trades) available to download for research. |
| Arena | Upload and validation. Each strategy runs isolated, with no network access and capped resources. A scheduler runs many seeded matches per strategy per day. |
| Scoring | A rating updated from finishing position across matches. The leaderboard shows rating, matches played and average profit. A second board ranks market making: volume quoted and spread earned. |
| Results and accounts | A page per match with profit over time, trades and a downloadable log. Sign-up by email, adults only, one active strategy per player. |

## Constraints: legal and safety

The design keeps the product outside gambling and financial regulation in Great Britain. This is a working assumption, not legal advice, and a solicitor should confirm it before launch.

- **Play money only.** No deposits, cash-out, transfers between players or prizes of value. Balances reset every match, and only the rating persists.
- **Invented assets only.** No market data licences are needed, and the product is described as a game, not as investing.
- **No user-posted content.** Leaving out chat and comments is intended to avoid Online Safety Act duties. Whether usernames and strategy names count needs checking.
- **Uploaded code is untrusted.** Isolation, no network, and limits on processor time, memory and storage are mandatory.
- **Minimal personal data.** Email address only, handled under UK data protection law.
- **Adults only.**

Adding purchases, prizes, real-world events or real money each changes the legal position and needs advice first.

## Success measures

Four measures decide whether version 1 worked. Targets are not set yet and should follow the closed test.

- **Activation:** share of sign-ups who submit a valid strategy.
- **Retention:** share of submitters who upload an improved strategy within seven days.
- **Ranking quality:** how closely rankings from two independent batches of matches agree.
- **Reliability:** share of matches that finish without a platform error, and no escapes from isolation.

## Milestones

The build runs in four milestones, and demand is tested at the second, before the costly hosted arena. No dates are set.

| Milestone | What is built | Done when |
| --- | --- | --- |
| 1. Core simulator | Matching engine, market simulation and house bots, all seeded | A match replays identically from its seed and the engine tests pass |
| 2. Strategy kit | Strategy interface, local runner, example strategy, sample data, short guide | An outside tester writes a strategy that beats the bots using only the guide |
| 3. Hosted arena | Upload, isolation, scheduler, leaderboard, match pages | A closed test group's strategies run daily for a week without incident |
| 4. Open beta | Public sign-up, dataset downloads, market-making board | Success measures have targets and are being tracked |

After version 1: manual trading, a live connection for AI agents, tournaments and seasons, then modes for teaching and hiring.

## Risks and open questions

Demand is the largest risk: the quant-interview niche is already served, and interest from a wider coding audience is unproven.

Risks:

- **Demand.** Mitigation: release the strategy kit to a small group before building the arena.
- **Isolation of uploaded code.** This is the main engineering risk and needs a security review before open beta.
- **Collusion.** One person can run several accounts that feed each other profit. Random seating and one active strategy per player reduce it.
- **A solved game.** If one strategy dominates, players stop iterating. Market rules may need to change by season.
- **Incumbents.** Firm-run competitions are free and carry prizes and a hiring brand.

Open questions:

- [ ] Is Python the only strategy language for version 1?
- [ ] Market rules: the fair price process, bot behaviour, match length and strategies per match.
- [ ] How do Python strategies connect to the C++ core: an in-process binding, or a separate process with a message protocol?
- [ ] Targets for the four success measures.
- [ ] Dates and who builds each milestone.
- [ ] Product name.
- [ ] When to take legal advice, and on which points first.
