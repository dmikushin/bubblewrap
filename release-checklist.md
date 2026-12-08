bubblewrap release checklist
============================

* Collect release notes
* Update version number in `CMakeLists.txt` (`project(bubblewrap VERSION ...)`)
* Commit the changes
* `cmake -S . -B _build && cmake --build _build && ctest --test-dir _build`
* Do any final smoke-testing, e.g. update a package, install and test it
* `git evtag sign v$VERSION`
    * Include the release notes in the tag message
* `git push --atomic origin main v$VERSION`
* https://github.com/containers/bubblewrap/releases/new
    * Fill in the new version's tag in the "Tag version" box
    * Title: `$VERSION`
    * Copy the release notes into the description
    * Upload the tarball built with `git archive --format=tar.gz --prefix=bubblewrap-$VERSION/ v$VERSION > bubblewrap-$VERSION.tar.gz`
    * Get the `sha256sum` of the tarball and append it to the description
    * `Publish release`
