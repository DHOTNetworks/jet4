package org.apache.poi.poifs.filesystem;

/**
 * Minimal compile-time stub for the optional Apache POI dependency.
 *
 * Jackcess only touches POI when it has to decode a *compound* OLE blob
 * (embedded documents, attachments).  The Phase 0 oracle dumps ordinary OLE
 * bytes and never enters that path, so this stub keeps the oracle build
 * self-contained and offline.  Any accidental compound-OLE access fails
 * loudly instead of silently returning wrong data.
 */
public interface Entry extends Iterable<Entry> {
    String getName();
}
