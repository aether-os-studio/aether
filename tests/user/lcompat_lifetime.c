#include <lcompat/driver.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <aether/boot.h>
#include <aether/umalloc.h>

static bool decline;
static unsigned int probes, releases, removals;

static void release(void *data) {
    /* LIFO devres must run this action before freeing its argument. */
    if (*(unsigned int *)data == 0xcafe)
        ++releases;
}

static int probe(struct pci_dev *dev, const struct pci_device_id *id) {
    (void)id;
    unsigned int *data = devm_kzalloc(&dev->dev, sizeof(*data), GFP_KERNEL);
    if (!data)
        return -ENOMEM;
    *data = 0xcafe;
    if (devm_add_action_or_reset(&dev->dev, release, data) ||
        pci_enable_device(dev) || pci_request_region(dev, 0, "lifetime"))
        return -EIO;
    void *base = pci_ioremap_bar(dev, 0);
    if (!base)
        return -EIO;
    ++probes;
    dev_set_drvdata(&dev->dev, base);
    return decline ? -ENODEV : 0;
}

static void remove_device(struct pci_dev *dev) {
    iounmap(dev_get_drvdata(&dev->dev));
    pci_release_region(dev, 0);
    pci_disable_device(dev);
    ++removals;
}

static const struct pci_device_id ids[] = {
    {PCI_DEVICE(PCI_VENDOR_ID_REDHAT, 0x0005)}, {0}};
static const struct pci_driver fixture = {.name = "lcompat-lifetime",
                                          .id_table = ids,
                                          .probe = probe,
                                          .remove = remove_device};
module_pci_driver(fixture);

int aether_main(const struct aether_bootstrap *boot) {
    struct umalloc_stats before, after;
    umalloc_stats(&before);
    for (unsigned int pass = 0; pass < 2; ++pass) {
        decline = pass == 0;
        if (lcompat_pci_probe(boot->devices) != AETHER_OK)
            return AETHER_FAULT;
        lcompat_pci_remove();
        umalloc_stats(&after);
        if (before.in_use != after.in_use || before.blocks != after.blocks)
            return AETHER_FAULT;
    }
    if (probes != 4 || releases != 4 || removals != 2)
        return AETHER_FAULT;
    static const char ok[] =
        "lcompat: probe rollback and removal released driver resources";
    return aether_log_print(AETHER_LOG_INFO, ok, sizeof(ok) - 1);
}
