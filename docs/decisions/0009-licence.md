# 0009: Licence

**State:** accepted.

Champagne's own code is under the GNU Lesser General Public License,
version 2.1 or (at your option) any later version (`LICENSE`), as Wine's is.

* **Unicorn.** Unicorn is GPL version 2 only. LGPL-2.1 code may be combined
  with it, so builds that include Unicorn are distributed under GPLv2 as a
  whole. The patches in `third_party/patches/unicorn/` change Unicorn and
  are GPLv2 like it. A build with another, non-GPL translator behind
  `cpu::Backend` could be LGPL ([0002](0002-unicorn.md)).
* **Why LGPL rather than GPL.** Changes to Champagne must still be shared,
  but its parts can be reused by programs under other licences. LGPL-2.1
  also lets anyone convert the code to GPL later; going from GPL to LGPL
  would need every contributor's consent.
* **Contributions** are accepted under the same licence.
* **Apple's software** (the 10.6 system each user supplies) is not part of
  Champagne and not covered by this licence.
