package org.apache.poi.poifs.filesystem;

import java.util.Collections;
import java.util.Iterator;

/** Minimal compile-time stub; see {@link Entry}. */
public interface DirectoryEntry extends Entry {
    Entry getEntry(String name);

    boolean hasEntry(String name);

    @Override
    default Iterator<Entry> iterator() {
        return Collections.emptyIterator();
    }
}
