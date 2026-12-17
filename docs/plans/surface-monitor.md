# The surface monitor

A trader opens a volatility surface their party published and reads it: the
picture, the grid of numbers behind it, one expiry's smile, and the facts that
make a strike column mean something. This is the client side of OreStudio's
journey *Read a published surface*
(`doc/knowledge/journeys/market_data/journey_read_a_published_surface.org`).
The server side shipped in Sprint 31's story *Read a party's published
surfaces*.

## Why now

Hedgr has drawn a surface in three dimensions through ImPlot3D since the
carpet was replaced (`docs/plans/remaining-work.md`). Until now no deployment
published a surface, so the window only ever showed its "nothing published"
state. That changed. Measured on `brave_hopper` on 2026-12-17, signed in as
Acme:

- the blueprint list holds **140 blueprints under 35 names**, one copy per
  party, because the list is not narrowed by party on the server;
- reading them as Acme's own party answers a **13 expiry by 5 strike** grid for
  the party's own surfaces (USDCAD, AUDUSD, GBPNZD, USDJPY, USDCZK, CHFJPY
  among them), and *"The surface … belongs to another party"* for every other
  party's copy.

So the window can now be checked against real grids, and as it stands the
Surface chooser mostly offers surfaces that are refused when opened.

## Two kinds: FX and IR

The window serves both kinds of volatility surface a party publishes. They
share the as-of rule, the party scoping and the publish facts, and differ in
shape:

| | FX | IR (swaption) |
|-|----|---------------|
| Blueprint list | `refdata.v1.fx_vol_surface_blueprints.list` | `refdata.v1.ir_vol_surface_blueprints.list` |
| Read | `marketdata.v1.ops.get_published_fx_vol_surface` | `marketdata.v1.ops.get_published_ir_vol_surface` |
| Identity | a pair | a currency, a volatility type (normal or lognormal) and a shift |
| Axes | expiry by strike | expiry by swap term by strike level |
| Strike meaning | convention and delta type, on the read | strike levels relative to the forward |
| Staleness | the read's verdict | not on the read |

An IR surface is a cube, so the window shows one sheet of it at a time: expiry
by term at one strike level (ATM by default), which is how a swaption desk
reads it. The smile of an IR surface is one expiry and one term across the
strike levels. An FX surface is a cube with one term, so the same model holds
both. OreStudio's provisioning gives each Acme party one IR surface
(USD-SWAPTION, normal volatility) beside its 35 FX surfaces.

## Acceptance

0. **FX and IR surfaces both open.** Every acceptance line below holds for an
   FX surface and for an IR (swaption) surface, except the stale verdict and
   the strike convention, which only the FX read states.
1. **Only the party's own surfaces are offered.** The Surface chooser and a
   `surface` instrument row open a blueprint of the session's party, never
   another party's copy of the same name. Switching party switches the list.
2. **The read states what the numbers mean.** The header names the model, the
   strike convention and the delta type, and says when the surface was
   published and by whom.
3. **A stale surface says so.** The deployment's own staleness verdict is shown
   as a badge with the instant. The client does not compute it again.
4. **The grid is readable as numbers.** A table with one row per expiry and one
   column per strike, headed by the axis labels, with the code behind each
   header available on hover.
5. **One expiry reads as a smile.** Picking an expiry draws its row across the
   strikes: put wing, ATM and call wing in the deployment's order. This needs no
   second read, because the smile is a row of the grid.
6. **The 3D surface is checked on a real grid.** The ImPlot3D mesh is drawn from
   a published 13 by 5 surface in the running app, not only in unit tests.
7. **Nothing published stays honest.** A party that holds a blueprint and has
   published nothing for it gets the deployment's sentence and no numbers.

## Out of scope

- Calibrating or publishing a surface. Both are writes on the deployment.
- A surface's history, or a comparison between two as-ofs.
- The rest of the pair's option convention (the switch tenor and the like),
  which lives on `refdata.v1.fx_option_conventions` and is not on this read.
- Other volatility kinds (cap and floor, equity, commodity, credit).

## Steps

Each step lands on its own with the suites green.

1. **The party's surfaces.** Keep each blueprint's `party_id`. The browser
   offers, and a surface instrument opens, only the blueprints of the session's
   party. Live check: every surface the chooser offers on `brave_hopper` reads
   a grid.
2. **What the read states.** Carry the model, the strike convention, the delta
   type, the staleness verdict, and the publish instant and publisher from the
   read into `surface_row`, and draw them in the header, with the stale badge.
3. **IR surfaces.** Read the IR blueprints beside the FX ones, each blueprint
   carrying its kind, and read an IR surface through its own operation. The
   surface table holds a cube (expiry, term, strike); an FX surface is a cube
   with one term. The window names the kind's identity (pair, or currency with
   volatility type and shift) and, for IR, offers the strike level whose sheet
   is drawn.
4. **The grid and the smile.** The window gains a view switch: *Surface* (the
   3D mesh), *Grid* (the table) and *Smile* (one expiry's row, with an expiry
   chooser, and for IR a term chooser). The grid and the smile are views of
   the row already held.
5. **Seen running.** Open a published surface in the app against
   `brave_hopper`, check each view, and record what was seen in
   `docs/verification/volatility-surfaces.md`. Done with live grids painted
   through the real window (`[.live-surface-capture]`), which found the NaN
   crash; a run of the app itself waits on the operator's store.
