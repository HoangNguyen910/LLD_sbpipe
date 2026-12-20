#  make            (KDIR mặc định ~/linux-5.15.163)
#  make KDIR=/lib/modules/$(uname -r)/build
#  make deploy     (copy sang VM QEMU)
all:
	$(MAKE) -C driver
	$(MAKE) -C tests

deploy:
	./scripts/deploy.sh

clean:
	$(MAKE) -C driver clean
	$(MAKE) -C tests clean

.PHONY: all deploy clean
