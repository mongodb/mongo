set -o errexit

# The image's /usr/local/bin/lein may require a newer JDK than the image ships.
# Pin it to a Java-8-compatible Leiningen.
"src/evergreen/do_jepsen_setup/pin_lein.sh"

cd src

git clone --branch=v0.8.0-jepsen-mongodb-master --depth=1 https://x-access-token:${github_token}@github.com/10gen/jepsen.git jepsen-mongodb
cd jepsen-mongodb

lein install
