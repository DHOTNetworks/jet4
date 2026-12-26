package org.apache.poi.poifs.filesystem;

import java.util.Collections;
import java.util.Iterator;

/** Minimal compile-time stub; see {@link Entry}. */
public interface DocumentEntry extends Entry {
    long getSize();

    @Override
    default Iterator<Entry> iterator() {
        return Collections.emptyIterator();
    }
}
