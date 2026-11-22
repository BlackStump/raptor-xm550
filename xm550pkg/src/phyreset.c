/* phyreset [ifname] -- reset an Ethernet PHY over MII and restart autonegotiation.
 *
 * For a PHY that does not recover from a warm reboot (XM550 M5: after
 * `reboot` the link goes up and down every couple of seconds until the
 * power is cut). Writes BMCR (register 0) bit 15 (reset), waits for it to
 * clear, then sets autonegotiation enable + restart (bits 12 and 9). Uses
 * the kernel's MII ioctls, so it needs no mii-tool or ethtool.
 */
#include <linux/mii.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fd;
static struct ifreq ifr;

static struct mii_ioctl_data *mii(void) { return (struct mii_ioctl_data *)&ifr.ifr_data; }

static int rd(int reg)
{
	mii()->reg_num = reg;
	if (ioctl(fd, SIOCGMIIREG, &ifr) < 0)
		return -1;
	return mii()->val_out;
}

static int wr(int reg, int val)
{
	mii()->reg_num = reg;
	mii()->val_in = val;
	return ioctl(fd, SIOCSMIIREG, &ifr);
}

int main(int argc, char **argv)
{
	const char *ifn = argc > 1 ? argv[1] : "eth0";
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, ifn, IFNAMSIZ - 1);
	if (fd < 0 || ioctl(fd, SIOCGMIIPHY, &ifr) < 0) {
		perror("SIOCGMIIPHY");
		return 1;
	}
	printf("%s: PHY at %d, BMCR 0x%04x BMSR 0x%04x\n", ifn, mii()->phy_id, rd(MII_BMCR),
	       rd(MII_BMSR));
	if (wr(MII_BMCR, BMCR_RESET) < 0) {
		perror("write BMCR reset");
		return 1;
	}
	for (int i = 0; i < 50 && (rd(MII_BMCR) & BMCR_RESET); i++)
		usleep(10000);
	wr(MII_BMCR, BMCR_ANENABLE | BMCR_ANRESTART);
	printf("%s: PHY reset, autonegotiation restarted (BMCR 0x%04x)\n", ifn, rd(MII_BMCR));
	return 0;
}
