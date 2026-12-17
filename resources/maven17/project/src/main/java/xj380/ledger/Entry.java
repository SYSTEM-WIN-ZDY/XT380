// SPDX-License-Identifier: Apache-2.0
package xj380.ledger;

public final class Entry {
    public final long id;
    public final String name;
    public final long amount;

    Entry(long id, String name, long amount) {
        this.id = id;
        this.name = name;
        this.amount = amount;
    }
}
