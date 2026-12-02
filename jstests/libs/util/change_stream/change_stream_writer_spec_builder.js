/**
 * Packages one writer's command walk into a WriterSpec. The constructor takes the
 * spec-agnostic args PLUS the model-pack's command-generator INSTANCE. Each build()
 * call draws a fresh writer seed from the builder's Random stream.
 */
class WriterSpecBuilder {
    constructor({testName, seed, generator, useSession = false}) {
        assert(generator !== undefined, "WriterSpecBuilder requires a command-generator instance");
        Object.assign(this, {testName, seed, generator, useSession, seq: 0});
    }

    build(model, params) {
        const seq = this.seq++;
        const writerSeed = this.seed + seq;
        this.generator.setSeed(writerSeed);
        const instanceName = `${this.testName}_writer${seq}`;
        jsTest.log.info(`Writer spec ${instanceName}: using seed ${writerSeed}`);
        return {
            instanceName,
            commands: this.generator.generateCommands(model, params),
            seed: writerSeed,
            useSession: this.useSession,
        };
    }
}

export {WriterSpecBuilder};
