# Third-party licenses

The Apache-2.0 license in `LICENSE` applies only to original Aether OS
material, unless a file or directory says otherwise. It does not relicense
third-party source or generated copies of third-party source.

## GNU C Library

The build downloads GNU C Library (glibc) 2.44 from the GNU project and
installs an Aether-specific port over that checkout. glibc is primarily
licensed under the GNU Lesser General Public License, version 2.1 or later
(LGPL-2.1-or-later), with some files under the GNU General Public License.
The exact license and copyright notices are those distributed with the glibc
source, including its `COPYING*` files.

The files under `user/ports/glibc` are an overlay for that upstream checkout.
Some are original Aether port code; others adapt or include glibc interfaces
and must be reviewed against the upstream file they replace or modify. This
directory is therefore not covered wholesale by Apache-2.0. Preserve the
applicable upstream notices and license terms when redistributing the glibc
source or a source distribution containing this overlay.

The glibc license does not impose a general “ten line” or “ten item” rule.
Whether a fragment is copyrightable and which license obligations apply are
fact-specific. Do not rely on line counts as a substitute for source review.

## Other dependencies

Linux drivers and SDK headers come from the release pinned in
`user/bootstrap.d/10-sources.yml` and retain their upstream licenses.
Driver packages install license notices under `/usr/share/licenses/`.

Other vendored or fetched dependencies retain their own licenses. Before
redistributing a release, keep each dependency's license and copyright files,
record the source version and URL, and check the dependency's redistribution
conditions. In particular, review `user/sources`, `user/ports`, and package
metadata before publishing a source archive or binary image.
