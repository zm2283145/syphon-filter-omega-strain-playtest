# Optional, isolated PS2 compatibility service. Prepared context only; never build from the repo root.
# Ubuntu 16.04 / OpenSSL 1.0.2 is the legacy stack used by upstream clank-dnas.
# Runtime compatibility with a real PS2 must be tested; see README.md.
FROM ubuntu:16.04
RUN apt-get update && apt-get install -y --no-install-recommends \
    apache2 libapache2-mod-php7.0 openssl ca-certificates
RUN a2enmod ssl && a2dissite 000-default && \
    printf 'Listen 443\n' > /etc/apache2/ports.conf
COPY www/ /var/www/
COPY source/ /opt/dnas-source/
COPY apache.cfg /etc/apache2/sites-available/omega-dnas.conf
COPY entrypoint.sh /usr/local/bin/omega-dnas
RUN a2ensite omega-dnas && chmod 755 /usr/local/bin/omega-dnas && \
    printf 'display_errors=Off\nlog_errors=On\nexpose_php=Off\n' > /etc/php/7.0/apache2/conf.d/99-dnas.ini
EXPOSE 443/tcp
ENTRYPOINT ["/usr/local/bin/omega-dnas"]
